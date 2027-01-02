#include "video_compare.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include "conversion_geometry.h"
#include "ffmpeg.h"
#include "frame_buffer_budget.h"
#include "frame_metadata.h"
#include "hdr_metadata.h"
#include "hdr_native.h"
#include "keyframe_navigation.h"
#include "metrics_jobs.h"
#include "playback_navigation.h"
#include "playback_seek.h"
#include "playback_timing.h"
#include "scope_manager.h"
#include "scope_window.h"
#include "sdl_event_info.h"
#include "side_aware_logger.h"
#include "sorted_flat_deque.h"
#include "string_utils.h"
#include "video_filter_context.h"
#include "video_filter_state.h"
#include "video_frame_buffer_pool.h"
extern "C" {
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
}

static constexpr size_t QUEUE_SIZE = 5;

static constexpr uint32_t SLEEP_PERIOD_MS = 10;

static constexpr uint32_t ONE_SECOND_US = 1000 * 1000;
static constexpr int64_t RESYNC_UPDATE_RATE_US = ONE_SECOND_US / 10;
static constexpr uint32_t NOMINAL_FPS_UPDATE_RATE_US = 1 * ONE_SECOND_US;

static bool env_flag_enabled(const char* name) {
  const char* v = std::getenv(name);
  if (v == nullptr) {
    return false;
  }

  return (v[0] == '1') || (v[0] == 'y') || (v[0] == 'Y') || (v[0] == 't') || (v[0] == 'T');
}

static auto avpacket_deleter = [](AVPacket* packet) {
  av_packet_unref(packet);
  delete packet;
};

static auto avframe_deleter = [](AVFrame* frame) { av_frame_free(&frame); };

static inline std::pair<size_t, size_t> calculate_max_dest_dimensions(const std::map<Side, std::unique_ptr<VideoFilterer>>& video_filterers) {
  size_t max_w = 0;
  size_t max_h = 0;

  for (const auto& pair : video_filterers) {
    max_w = std::max(max_w, pair.second->dest_width());
    max_h = std::max(max_h, pair.second->dest_height());
  }

  return {max_w, max_h};
}

static inline std::pair<size_t, size_t> calculate_canvas_dimensions(const VideoCompareConfig& config, const std::map<Side, std::unique_ptr<VideoFilterer>>& video_filterers) {
  if (config.conversion_size.mode == ConversionSizeMode::Explicit) {
    return {static_cast<size_t>(config.conversion_size.width), static_cast<size_t>(config.conversion_size.height)};
  }

  return calculate_max_dest_dimensions(video_filterers);
}

static inline double calculate_shortest_duration_seconds(const std::map<Side, std::unique_ptr<Demuxer>>& demuxers) {
  double shortest = std::numeric_limits<double>::max();

  for (const auto& pair : demuxers) {
    shortest = std::min(shortest, pair.second->duration() * AV_TIME_TO_SEC);
  }

  return shortest;
}

static const int64_t NEAR_ZERO_TIME_SHIFT_THRESHOLD = playback_timing::time_ms_to_av_time(0.5);

static bool compare_av_dictionaries(AVDictionary* dict1, AVDictionary* dict2) {
  if (av_dict_count(dict1) != av_dict_count(dict2)) {
    return false;
  }

  AVDictionaryEntry* entry1 = nullptr;
  AVDictionaryEntry* entry2 = nullptr;

  while ((entry1 = av_dict_get(dict1, "", entry1, AV_DICT_IGNORE_SUFFIX))) {
    entry2 = av_dict_get(dict2, entry1->key, nullptr, 0);

    if (!entry2 || std::string(entry1->value) != std::string(entry2->value)) {
      return false;
    }
  }

  return true;
}

static bool produces_same_decoded_video(const VideoCompareConfig& config) {
  if (config.right_videos.empty()) {
    return false;
  }

  const auto matches_left_decode_source = [&](const InputVideo& right_video) {
    return (config.left.file_name == right_video.file_name) && (config.left.demuxer == right_video.demuxer) && (config.left.decoder == right_video.decoder) && (config.left.hw_accel_spec == right_video.hw_accel_spec) &&
           compare_av_dictionaries(config.left.demuxer_options, right_video.demuxer_options) && compare_av_dictionaries(config.left.decoder_options, right_video.decoder_options) &&
           compare_av_dictionaries(config.left.hw_accel_options, right_video.hw_accel_options);
  };

  return std::all_of(config.right_videos.begin(), config.right_videos.end(), matches_left_decode_source);
}

static inline AVPixelFormat determine_pixel_format(const VideoCompareConfig& config) {
  return config.use_10_bpc ? AV_PIX_FMT_RGB48LE : AV_PIX_FMT_RGB24;
}

static inline int determine_sws_flags(const bool fast) {
  return fast ? SWS_FAST_BILINEAR : (SWS_BICUBIC | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND);
}

static inline bool use_fast_input_alignment(const VideoCompareConfig& config) {
  return config.fast_input_alignment;
}

// Every comparison input has its own converted frame history, even when decoding is shared.
static void warn_about_frame_buffer_size(const std::map<Side, std::unique_ptr<FormatConverter>>& converters, const size_t frames_per_input) {
  const int system_ram_mib = SDL_GetSystemRAM();

  if (system_ram_mib <= 0 || frames_per_input <= 1) {
    return;
  }

  uint64_t bytes_per_frame_set = 0;

  for (const auto& entry : converters) {
    const auto& converter = *entry.second;

    const auto width = converter.dest_width();
    const auto height = converter.dest_height();

    if (width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max()) {
      return;
    }

    const int bytes = VideoFrameBufferPool::allocation_size(static_cast<int>(width), static_cast<int>(height), converter.dest_pixel_format());

    if (bytes <= 0 || std::numeric_limits<uint64_t>::max() - bytes_per_frame_set < static_cast<uint64_t>(bytes)) {
      return;
    }

    bytes_per_frame_set += bytes;
  }

  const uint64_t suggested = frame_buffer_budget::suggested_frame_count(bytes_per_frame_set, frames_per_input, system_ram_mib);

  if (suggested != 0) {
    constexpr double gib = 1024.0 * 1024 * 1024;
    std::cerr << "WARNING: At " << frames_per_input << " frames per input, the frame buffer alone can use about " << string_sprintf("%.1f", static_cast<double>(bytes_per_frame_set) * frames_per_input / gib) << " GiB of "
              << string_sprintf("%.1f", system_ram_mib / 1024.0) << " GiB of system RAM. If playback stutters, try -f " << suggested << "." << std::endl;
  }
}

static void sleep_for_ms(const uint32_t ms) {
  std::chrono::milliseconds sleep(ms);
  std::this_thread::sleep_for(sleep);
}

static void wait_for_next_frame(const int64_t idle_us) {
  // SDL waits in whole milliseconds. Leave the last millisecond to the
  // high-resolution clock and a small allowance for scheduling jitter.
  constexpr int64_t wake_margin_us = 150;

  if (idle_us >= 2000) {
    SDL_WaitEventTimeout(nullptr, static_cast<int>(std::min<int64_t>(idle_us / 1000 - 1, 4)));
  } else if (idle_us > wake_margin_us) {
    std::this_thread::sleep_for(std::chrono::microseconds(idle_us - wake_margin_us));
  }
}

// Show a centered "Press H for help" hint the first time video-compare runs.
// An empty marker in the SDL per-user preference directory records that the hint was shown.
// Persistence failures are ignored so startup can continue.
static void maybe_show_first_launch_help_hint(Display& display) {
  char* pref_path = SDL_GetPrefPath("Pixop", "video-compare");
  if (pref_path == nullptr) {
    std::cerr << "Unable to locate preferences directory; skipping first-launch help hint (" << SDL_GetError() << ")" << std::endl;
    return;
  }

  const std::string marker_path = std::string(pref_path) + "help_hint_seen";

  SDL_free(pref_path);

  std::ifstream marker(marker_path.c_str());
  if (marker) {
    return;
  }

  display.set_pending_message("Press H for help");

  std::ofstream created(marker_path.c_str());

  if (!created) {
    std::cerr << "Unable to record first-launch help hint (" << marker_path << ")" << std::endl;
  }
}

VideoCompare::~VideoCompare() = default;

VideoCompare::VideoCompare(const VideoCompareConfig& config, playback_keyframe::KeyframeNavigationLandingObserver keyframe_landing_observer)
    : config_(config),
      same_decoded_video_both_sides_(produces_same_decoded_video(config)),
      auto_loop_mode_(config.auto_loop_mode),
      frame_buffer_size_(config.frame_buffer_size),
      time_shift_(config.time_shift),
      time_shift_offset_av_time_(playback_timing::time_ms_to_av_time(static_cast<double>(config.time_shift.offset_ms))),
      keyframe_landing_observer_(std::move(keyframe_landing_observer)) {
  auto install_processor = [&](auto& processor_map, const ReadyToSeek::ProcessorThread thread, const Side& side, auto processor) {
    processor_map[side] = std::move(processor);
    ready_to_seek_.init(thread, side);
  };

  // Initialize all right videos
  if (config.right_videos.empty()) {
    throw std::logic_error{"At least one right video must be supplied"};
  }

  hdr_native::validate_native_hdr_cli_options(config_);

  // Initialize left video demuxer and decoder
  install_processor(demuxers_, ReadyToSeek::ProcessorThread::Demultiplexer, LEFT, std::make_unique<Demuxer>(LEFT, config.left.demuxer, config.left.file_name, config.left.demuxer_options, config.left.decoder_options));

  install_processor(
      video_decoders_,
      ReadyToSeek::ProcessorThread::Decoder,
      LEFT,
      std::make_unique<VideoDecoder>(LEFT, config.left.decoder, config.left.hw_accel_spec, demuxers_[LEFT]->video_codec_parameters(), config.left.peak_luminance_nits, config.left.hw_accel_options, config.left.decoder_options));

  // Initialize all right video demuxers and decoders
  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    const auto& right_config = config.right_videos[i];
    Side right_side = Side::Right(i);

    // Store file name in the unified map
    right_video_info_[right_side].file_name = right_config.file_name;

    install_processor(demuxers_, ReadyToSeek::ProcessorThread::Demultiplexer, right_side, std::make_unique<Demuxer>(right_side, right_config.demuxer, right_config.file_name, right_config.demuxer_options, right_config.decoder_options));

    install_processor(
        video_decoders_,
        ReadyToSeek::ProcessorThread::Decoder,
        right_side,
        std::make_unique<VideoDecoder>(
            right_side, right_config.decoder, right_config.hw_accel_spec, demuxers_[right_side]->video_codec_parameters(), right_config.peak_luminance_nits, right_config.hw_accel_options, right_config.decoder_options));
  }

  const auto native_color_tags = hdr_native::qualify_native_inputs(config_, video_decoders_, demuxers_);

  // Create VideoFilterContext to manage all videos for consistent auto-filter determination
  VideoFilterContext video_filter_context;
  video_filter_context.add(LEFT, demuxers_[LEFT].get(), video_decoders_[LEFT].get(), config.left.color_trc);

  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    const auto& right_config = config.right_videos[i];
    Side right_side = Side::Right(i);

    video_filter_context.add(right_side, demuxers_[right_side].get(), video_decoders_[right_side].get(), right_config.color_trc);
  }

  // Initialize filterers using VideoFilterContext for consistent auto-filter determination
  install_processor(
      video_filterers_,
      ReadyToSeek::ProcessorThread::Filterer,
      LEFT,
      std::make_unique<VideoFilterer>(
          LEFT,
          demuxers_[LEFT].get(),
          video_decoders_[LEFT].get(),
          config.left.tone_mapping_mode,
          config.left.tone_map_algorithm,
          config.left.boost_tone,
          config.left.video_filters,
          config.left.color_space,
          config.left.color_range,
          config.left.color_primaries,
          config.left.color_trc,
          &video_filter_context,
          config.disable_auto_filters,
          config.native_hdr,
          config.native_hdr ? &native_color_tags.at(LEFT) : nullptr));

  // For each right video, use VideoFilterContext for auto-filter determination
  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    const auto& right_config = config.right_videos[i];
    Side right_side = Side::Right(i);

    install_processor(
        video_filterers_,
        ReadyToSeek::ProcessorThread::Filterer,
        right_side,
        std::make_unique<VideoFilterer>(
            right_side,
            demuxers_[right_side].get(),
            video_decoders_[right_side].get(),
            right_config.tone_mapping_mode,
            right_config.tone_map_algorithm,
            right_config.boost_tone,
            right_config.video_filters,
            right_config.color_space,
            right_config.color_range,
            right_config.color_primaries,
            right_config.color_trc,
            &video_filter_context,
            config.disable_auto_filters,
            config.native_hdr,
            config.native_hdr ? &native_color_tags.at(right_side) : nullptr));
  }

  // Calculate canvas dimensions from conversion-size policy
  {
    const auto dims = calculate_canvas_dimensions(config_, video_filterers_);
    canvas_width_ = dims.first;
    canvas_height_ = dims.second;
  }

  // Initialize format converters
  const bool initial_fast_input_alignment = use_fast_input_alignment(config_);
  recreate_format_converters(determine_sws_flags(initial_fast_input_alignment));

  // Calculate shortest duration
  shortest_duration_ = calculate_shortest_duration_seconds(demuxers_);

  timer_ = std::make_unique<Timer>();

  // Initialize queues for all videos
  for (const auto& pair : demuxers_) {
    const Side& side = pair.first;
    packet_queues_[side] = std::make_unique<PacketQueue>(QUEUE_SIZE);
    decoded_frame_queues_[side] = std::make_shared<DecodedFrameQueue>(QUEUE_SIZE);
    seek_frames_.emplace(side, playback_seek::NearestFrame<AVFrameUniquePtr>{});
    filtered_frame_queues_[side] = std::make_unique<FrameQueue>(QUEUE_SIZE);
    converted_frame_queues_[side] = std::make_unique<FrameQueue>(QUEUE_SIZE);

    // Create every entry before the decoder threads access the map.
    media_frame_detection_states_[side];
  }

  auto dump_video_info = [&](const Side& side, const InputVideo& input) {
    const std::string dimensions = string_sprintf("%dx%d", video_decoders_[side]->width(), video_decoders_[side]->height());
    const std::string pixel_format_and_color_space =
        stringify_pixel_format(video_decoders_[side]->pixel_format(), video_decoders_[side]->color_range(), video_decoders_[side]->color_space(), video_decoders_[side]->color_primaries(), video_decoders_[side]->color_trc());

    std::string aspect_ratio;

    if (video_decoders_[side]->is_anamorphic(demuxers_[side].get())) {
      const AVRational display_aspect_ratio = video_decoders_[side]->display_aspect_ratio(demuxers_[side].get());
      aspect_ratio = string_sprintf(" [DAR %d:%d]", display_aspect_ratio.num, display_aspect_ratio.den);
    }

    // clang-format off
    auto info = string_sprintf(
      "Input: %9s%s, %s, %s, %s, %s, %s, %s, %s, %s, %s",
      dimensions.c_str(),
      aspect_ratio.c_str(),
      format_duration(demuxers_[side]->duration() * AV_TIME_TO_SEC).c_str(),
      stringify_frame_rate(demuxers_[side]->guess_frame_rate(), video_decoders_[side]->codec_context()->field_order).c_str(),
      stringify_decoder(video_decoders_[side].get()).c_str(),
      pixel_format_and_color_space.c_str(),
      demuxers_[side]->format_name().c_str(),
      input.file_name.c_str(),
      stringify_file_size(demuxers_[side]->file_size(), 2).c_str(),
      stringify_bit_rate(demuxers_[side]->bit_rate(), 1).c_str(),
      video_filterers_[side]->resolved_filter_description().c_str()
    );
    // clang-format on

    if (input.hdr.gain != 1.0F) {
      info += string_sprintf(", HDR gain %.7g×", input.hdr.gain);
    }

    sa_log_info(side, info);
  };

  dump_video_info(LEFT, config.left);

  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    dump_video_info(Side::Right(i), config.right_videos[i]);
  }

  // Initialize metadata overlay
  auto collect_metadata = [&](const Side& side) -> VideoMetadata {
    VideoMetadata metadata;

    const std::string dimensions = string_sprintf("%dx%d", video_decoders_[side]->width(), video_decoders_[side]->height());
    metadata.set(MetadataProperties::RESOLUTION, dimensions);

    const AVRational sample_aspect_ratio = video_decoders_[side]->sample_aspect_ratio(demuxers_[side].get(), true);
    const AVRational display_aspect_ratio = video_decoders_[side]->display_aspect_ratio(demuxers_[side].get());

    if (sample_aspect_ratio.num > 0) {
      metadata.set(MetadataProperties::SAMPLE_ASPECT_RATIO, string_sprintf("%d:%d", sample_aspect_ratio.num, sample_aspect_ratio.den));
      metadata.set(MetadataProperties::DISPLAY_ASPECT_RATIO, string_sprintf("%d:%d", display_aspect_ratio.num, display_aspect_ratio.den));
    } else {
      metadata.set(MetadataProperties::SAMPLE_ASPECT_RATIO, "unknown");
      metadata.set(MetadataProperties::DISPLAY_ASPECT_RATIO, "unknown");
    }

    metadata.set(MetadataProperties::CODEC, video_decoders_[side]->codec()->name);
    metadata.set(MetadataProperties::FRAME_RATE, stringify_frame_rate_only(demuxers_[side]->guess_frame_rate()));
    metadata.set(MetadataProperties::FIELD_ORDER, stringify_field_order(video_decoders_[side]->codec_context()->field_order, "unknown"));
    metadata.set(MetadataProperties::DURATION, format_duration(demuxers_[side]->duration() * AV_TIME_TO_SEC));

    metadata.set(MetadataProperties::BIT_RATE, stringify_bit_rate(demuxers_[side]->bit_rate(), 1));
    metadata.set(MetadataProperties::FILE_SIZE, stringify_file_size(demuxers_[side]->file_size(), 2));
    metadata.set(MetadataProperties::CONTAINER, demuxers_[side]->format_name());

    metadata.set(MetadataProperties::PIXEL_FORMAT, av_get_pix_fmt_name(video_decoders_[side]->pixel_format()));
    metadata.set(MetadataProperties::COLOR_SPACE, av_color_space_name(video_decoders_[side]->color_space()));
    metadata.set(MetadataProperties::COLOR_PRIMARIES, av_color_primaries_name(video_decoders_[side]->color_primaries()));
    metadata.set(MetadataProperties::TRANSFER_CURVE, av_color_transfer_name(video_decoders_[side]->color_trc()));
    metadata.set(MetadataProperties::COLOR_RANGE, av_color_range_name(video_decoders_[side]->color_range()));

    metadata.set(MetadataProperties::HARDWARE_ACCELERATION, video_decoders_[side]->is_hw_accelerated() ? video_decoders_[side]->hw_accel_name() : "None");
    metadata.set(MetadataProperties::FILTERS, video_filterers_[side]->resolved_filter_description());

    return metadata;
  };

  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    Side right_side = Side::Right(i);
    right_video_info_[right_side].metadata = collect_metadata(right_side);
  }

  left_video_metadata_ = collect_metadata(LEFT);

  update_decoder_mode(time_shift_offset_av_time_);

  const Side active_right = Side::Right(active_right_index_);
  const auto right_it = right_video_info_.find(active_right);

  const std::string right_file_name = (right_it != right_video_info_.end()) ? right_it->second.file_name : right_video_info_.begin()->second.file_name;

  hdr_output::Inputs hdr_inputs;

  if (config_.native_hdr) {
    hdr_inputs.left = config_.left.hdr;

    for (const auto& right : config_.right_videos) {
      hdr_inputs.right.push_back(right.hdr);
    }
  }

  has_unseekable_input_ = std::any_of(demuxers_.cbegin(), demuxers_.cend(), [](const auto& pair) { return pair.second->unseekable(); });

  std::string nearest_seek_blocker;

  if (config_.nearest_frame_seeking == NearestFrameSeeking::Disabled) {
    nearest_seek_blocker = "--nearest-frame-seeking false";
  } else if (has_unseekable_input_) {
    nearest_seek_blocker = "unseekable input";
  } else if (time_shift_.multiplier.num != time_shift_.multiplier.den) {
    nearest_seek_blocker = "time multiplier";
  } else if (config_.nearest_frame_seeking == NearestFrameSeeking::Auto) {
    for (const auto& pair : video_filterers_) {
      const auto& filter = pair.second->unsupported_seek_filter();

      if (!filter.empty()) {
        nearest_seek_blocker = "custom filter: " + filter;
        break;
      }
    }
  }

  allow_nearest_ = nearest_seek_blocker.empty();

  display_ = std::make_unique<Display>(
      config_.display_number,
      config_.display_mode,
      config_.verbose,
      std::move(nearest_seek_blocker),
      config_.fit_window_to_usable_bounds,
      config_.high_dpi_allowed,
      config_.ui_scale,
      config_.font_selection,
      config_.aspect_lock_mode,
      config_.aspect_view_mode,
      config_.use_10_bpc,
      config_.native_hdr,
      use_fast_input_alignment(config_),
      config_.bilinear_texture_filtering,
      config_.conversion_fit,
      config_.window_size,
      canvas_width_,
      canvas_height_,
      shortest_duration_,
      config_.wheel_sensitivity,
      config_.start_in_subtraction_mode,
      config_.start_in_fullscreen,
      config_.left.file_name,
      right_file_name,
      std::move(hdr_inputs),
      config_.hdr_text_boost,
      config_.hdr_output,
      config_.metrics.external() ? MetricShortcuts::FrameAndSequence : MetricShortcuts::FrameOnly);

  display_->set_num_right_videos(right_video_info_.size());
  display_->set_active_right_index(active_right_index_);
  display_->update_metadata(left_video_metadata_, right_video_info_[active_right].metadata);

  scope_manager_ = std::make_unique<ScopeManager>(config.scopes, config.use_10_bpc, config.display_number, config.native_hdr);

  // Move focus to main window if any scope windows are enabled
  if (config.scopes.histogram || config.scopes.vectorscope || config.scopes.waveform) {
    display_->focus_main_window();
  }

  warn_about_frame_buffer_size(format_converters_, frame_buffer_size_);

  // Display is constructed (SDL is initialized and the centered-message path is ready).
  maybe_show_first_launch_help_hint(*display_);
}

void VideoCompare::recreate_format_converter_for_side(const Side& side, const int sws_flags) {
  const AVPixelFormat output_pixel_format = determine_pixel_format(config_);

  const auto& filterer = video_filterers_.at(side);
  const auto& input = side.is_left() ? config_.left : config_.right_videos.at(side.right_index());

  ready_to_seek_.init(ReadyToSeek::ProcessorThread::Converter, side);
  format_converters_[side] = std::make_unique<FormatConverter>(
      filterer->dest_width(),
      filterer->dest_height(),
      canvas_width_,
      canvas_height_,
      filterer->dest_pixel_format(),
      output_pixel_format,
      video_decoders_[side]->color_space(),
      video_decoders_[side]->color_range(),
      config_.conversion_fit,
      side,
      sws_flags,
      config_.native_hdr,
      input.hdr.gain,
      input.hdr.levels.hlg);
}

void VideoCompare::recreate_format_converters(const int sws_flags) {
  format_converters_.clear();

  for (const auto& pair : video_filterers_) {
    recreate_format_converter_for_side(pair.first, sws_flags);
  }
}

void VideoCompare::operator()() {
  // Launch all threads
  for (const auto& pair : demuxers_) {
    const Side& side = pair.first;

    stages_.emplace_back([this, side]() { demultiplex(side); });
    stages_.emplace_back([this, side]() { decode_video(side); });
    stages_.emplace_back([this, side]() { filter_video(side); });
    stages_.emplace_back([this, side]() { format_convert_video(side); });
  }

  compare();

  for (auto& stage : stages_) {
    stage.join();
  }

  exception_holder_.rethrow_stored_exception();
}

void VideoCompare::demultiplex(const Side& side) {
  ScopedLogSide scoped_log_side(side);

  try {
    while (keep_running()) {
      // Wait for decoder to drain
      if (seeking_ && ready_to_seek_.get(ReadyToSeek::ProcessorThread::Decoder, side)) {
        ready_to_seek_.set(ReadyToSeek::ProcessorThread::Demultiplexer, side);

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      // Sleep if we are finished for now
      if (packet_queues_[side]->is_stopped() || (side.is_right() && single_decoder_mode_)) {
        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      // Create AVPacket
      AVPacketUniquePtr packet{new AVPacket, avpacket_deleter};
      av_init_packet(packet.get());
      packet->data = nullptr;

      // Read frame into AVPacket
      if (!(*demuxers_[side])(*packet)) {
        // Enter wait state if EOF
        packet_queues_[side]->stop();
        continue;
      }

      // Move into queue if first video stream
      if (packet->stream_index == demuxers_[side]->video_stream_index()) {
        packet_queues_[side]->push(std::move(packet));
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

void VideoCompare::decode_video(const Side& side) {
  ScopedLogSide scoped_log_side(side);

  try {
    const auto& demuxer = demuxers_.at(side);
    const int64_t start_pts = av_rescale_q(demuxer->video_start_time(), AV_R_MICROSECONDS, demuxer->time_base());

    while (keep_running()) {
      // Sleep if we are finished for now
      if (decoded_frame_queues_[side]->is_stopped() || (side.is_right() && single_decoder_mode_)) {
        if (seeking_ && !ready_to_seek_.get(ReadyToSeek::ProcessorThread::Decoder, side)) {
          // Flush the decoder
          video_decoders_[side]->flush();

          // Seeks are now OK
          ready_to_seek_.set(ReadyToSeek::ProcessorThread::Decoder, side);
        }

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      AVPacketUniquePtr packet{nullptr, avpacket_deleter};

      // Read packet from queue
      if (!packet_queues_[side]->pop(packet)) {
        // Flush remaining frames cached in the decoder
        while (process_packet(side, packet.get())) {
          ;
        }

        // A stopped queue can mean EOF, a seek or shutdown.
        const bool reached_eof = !seeking_ && !packet_queues_[side]->is_quit();
        media_frame_detection_states_.at(side).finish_decode(reached_eof, start_pts);
        decoded_frame_queues_[side]->stop();

        if (single_decoder_mode_) {
          for (auto& pair : decoded_frame_queues_) {
            if (pair.first.is_right()) {
              media_frame_detection_states_.at(pair.first).finish_decode(reached_eof, start_pts);
              pair.second->stop();
            }
          }
        }
        continue;
      }

      // If the packet didn't send, receive more frames and try again
      while (!seeking_ && !process_packet(side, packet.get())) {
        ;
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

bool VideoCompare::process_packet(const Side& side, AVPacket* packet) {
  bool sent = video_decoders_[side]->send(packet);

  while (true) {
    AVFrameSharedPtr frame_decoded{av_frame_alloc(), avframe_deleter};

    // If a whole frame has been decoded, adjust time stamps and add to queue
    if (!video_decoders_[side]->receive(frame_decoded.get(), demuxers_[side].get())) {
      break;
    }

    AVFrameSharedPtr frame_for_filtering;

    if (frame_decoded->format == video_decoders_[side]->hw_pixel_format()) {
      AVFrameSharedPtr sw_frame_decoded{av_frame_alloc(), avframe_deleter};

      // Transfer data from GPU to CPU
      if (av_hwframe_transfer_data(sw_frame_decoded.get(), frame_decoded.get(), 0) < 0) {
        throw std::runtime_error("Error transferring frame from GPU to CPU");
      }

      if (av_frame_copy_props(sw_frame_decoded.get(), frame_decoded.get()) < 0) {
        throw std::runtime_error("Copying SW frame properties");
      }

      frame_for_filtering = sw_frame_decoded;
    } else {
      frame_for_filtering = frame_decoded;
    }

    const int64_t pts = frame_for_filtering->pts;

    if (!decoded_frame_queues_[side]->push(frame_for_filtering)) {
      return sent;
    }

    media_frame_detection_states_.at(side).note_frame(pts);

    // Send the decoded frame to all right filterers when a single decoder drives all sides.
    if (single_decoder_mode_ && side.is_left()) {
      for (auto& pair : decoded_frame_queues_) {
        if (pair.first.is_right()) {
          pair.second->push(frame_for_filtering);
          media_frame_detection_states_.at(pair.first).note_frame(pts);
        }
      }
    }
  }

  return sent;
}

void VideoCompare::filter_decoded_frame(const Side& side, AVFrameSharedPtr frame_decoded) {
  auto& filter = *video_filterers_.at(side);

  if (!filter.send(frame_decoded.get())) {
    throw std::runtime_error("Error while feeding the filter graph");
  }

  auto& nearest = seek_frames_.at(side);
  auto& output = *filtered_frame_queues_.at(side);

  const auto push = [&](AVFrameUniquePtr&& frame) {
    if (config_.metrics.external()) {
      FrameMetadata::set_frame_rate(frame.get(), filter.output_frame_rate());
    }

    return output.push(std::move(frame));
  };

  while (true) {
    AVFrameUniquePtr frame_filtered{av_frame_alloc(), avframe_deleter};

    // get next filtered frame
    if (!filter.receive(frame_filtered.get())) {
      break;
    }

    if (!nearest.submit(std::move(frame_filtered), push)) {
      return;
    }
  }

  if (!frame_decoded) {
    nearest.submit({}, push);
  }
}

void VideoCompare::filter_video(const Side& side) {
  ScopedLogSide scoped_log_side(side);

  try {
    while (keep_running()) {
      if (filtered_frame_queues_[side]->is_stopped()) {
        if (seeking_) {
          ready_to_seek_.set(ReadyToSeek::ProcessorThread::Filterer, side);
        }

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      AVFrameSharedPtr frame_to_filter;

      if (decoded_frame_queues_[side]->pop(frame_to_filter)) {
        filter_decoded_frame(side, frame_to_filter);
      } else if (decoded_frame_queues_[side]->is_stopped() || seeking_) {
        // Close the filter source
        video_filterers_[side]->close_src();

        // Flush the filter graph
        filter_decoded_frame(side, nullptr);

        // Stop filtering
        filtered_frame_queues_[side]->stop();
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

void VideoCompare::format_convert_video(const Side& side) {
  ScopedLogSide scoped_log_side(side);
  VideoFrameBufferPool frame_pool;

  try {
    while (keep_running()) {
      if (converted_frame_queues_[side]->is_stopped()) {
        // Release cached buffers at EOF and during seeks. Frames still held by
        // the display or queues remain valid through their AVBufferRef owners.
        frame_pool.reset();

        if (seeking_) {
          ready_to_seek_.set(ReadyToSeek::ProcessorThread::Converter, side);
        }

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      AVFrameUniquePtr frame_filtered{nullptr, avframe_deleter};

      if (filtered_frame_queues_[side]->pop(frame_filtered)) {
        if (config_.native_hdr) {
          hdr_metadata::validate_hdr_filtered_frame(side.to_string(), *frame_filtered);
        }

        // scale and convert pixel format before pushing to frame queue for displaying
        AVFrameUniquePtr frame_converted{av_frame_alloc(), avframe_deleter};

        if (av_frame_copy_props(frame_converted.get(), frame_filtered.get()) < 0) {
          throw std::runtime_error("Copying filtered frame properties");
        }

        const int width = static_cast<int>(format_converters_[side]->dest_width());
        const int height = static_cast<int>(format_converters_[side]->dest_height());

        const AVPixelFormat format = format_converters_[side]->dest_pixel_format();
        frame_pool.allocate(frame_converted.get(), width, height, format);
        (*format_converters_[side])(frame_filtered.get(), frame_converted.get());

        if (config_.metrics.external()) {
          FrameMetadata::set_conversion_source(frame_converted.get(), frame_filtered.get(), format_converters_[side]->active_flags());
        }

        if (config_.native_hdr) {
          hdr_metadata::validate_hdr_converted_frame(side.to_string(), *frame_converted);
        }

        converted_frame_queues_[side]->push(std::move(frame_converted));
      } else if (filtered_frame_queues_[side]->is_stopped() || seeking_) {
        // Stop filtering
        converted_frame_queues_[side]->stop();
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

bool VideoCompare::keep_running() const {
  return !display_->get_quit() && !exception_holder_.has_exception();
}

void VideoCompare::quit_all_queues() {
  for (const auto& pair : demuxers_) {
    const Side& side = pair.first;

    converted_frame_queues_[side]->quit();
    filtered_frame_queues_[side]->quit();
    decoded_frame_queues_[side]->quit();
    packet_queues_[side]->quit();
  }
}

void VideoCompare::update_decoder_mode(const int64_t right_time_shift) {
  single_decoder_mode_ = same_decoded_video_both_sides_ && (av_q2d(time_shift_.multiplier) == 1.0) && right_time_shift > -NEAR_ZERO_TIME_SHIFT_THRESHOLD && right_time_shift < NEAR_ZERO_TIME_SHIFT_THRESHOLD;
}

void VideoCompare::refresh_side_filter_metadata(const Side& side, const std::string& filters) {
  if (side.is_left()) {
    left_video_metadata_.set(MetadataProperties::FILTERS, filters);
  } else {
    right_video_info_[side].metadata.set(MetadataProperties::FILTERS, filters);
  }
}

bool VideoCompare::handle_pending_crop_request(const Side& active_right) {
  const PendingCropRequest crop_request = display_->get_and_clear_pending_crop_request();

  if (!crop_request.clear_requested && !crop_request.valid) {
    return false;
  }

  const video_filter_state::InteractiveCropTargets crop_targets = video_filter_state::resolve_interactive_crop_targets(crop_request.apply_left, crop_request.apply_right, crop_request.swap_left_right, crop_request.right_target_index);

  const video_filter_state::SelectedRight selected_right = video_filter_state::selected_right(crop_targets.right_index, right_video_info_.size());

  const Side resolved_left_side = LEFT;
  const Side resolved_right_side = selected_right.valid ? Side::Right(selected_right.index) : active_right;

  static constexpr int kMinCropDimension = 2;

  struct PreparedSideCrop {
    bool valid{false};
    bool no_content_intersection{false};
    SDL_Rect mapped{};
    SDL_Rect composed{};
  };

  auto prepare_crop_for_side = [&](const Side& side, const VideoFilterer::CropGeometry& geometry) -> PreparedSideCrop {
    PreparedSideCrop result;

    const int side_w = geometry.width;
    const int side_h = geometry.height;

    const auto crop_space = geometry.crop_space;

    if (canvas_width_ == 0 || canvas_height_ == 0) {
      return result;
    }
    if (side_w < kMinCropDimension || side_h < kMinCropDimension || crop_space.first < kMinCropDimension || crop_space.second < kMinCropDimension) {
      return result;
    }

    const auto clamp_to = [](const int value, const int min_value, const int max_value) { return std::max(min_value, std::min(value, max_value)); };

    SDL_Rect mapped;

    if (config_.conversion_fit == ConversionFit::Native) {
      const MappedContentRect mapped_content =
          canvas_selection_to_content_crop(ConversionFit::Native, static_cast<int>(canvas_width_), static_cast<int>(canvas_height_), side_w, side_h, {crop_request.rect.x, crop_request.rect.y, crop_request.rect.w, crop_request.rect.h});
      if (!mapped_content.valid) {
        result.no_content_intersection = true;
        return result;
      }

      mapped = {
          clamp_to(mapped_content.x, 0, side_w - 1),
          clamp_to(mapped_content.y, 0, side_h - 1),
          std::max(kMinCropDimension, mapped_content.width),
          std::max(kMinCropDimension, mapped_content.height),
      };
    } else {
      // Stretch mapping is the pre-helper formula so a positive 1px canvas selection
      // that rounds to 0 is still lifted to kMinCropDimension (see tests/test_conversion_geometry.cpp).
      mapped = {
          clamp_to(static_cast<int>(std::llround(static_cast<double>(crop_request.rect.x) * side_w / canvas_width_)), 0, side_w - 1),
          clamp_to(static_cast<int>(std::llround(static_cast<double>(crop_request.rect.y) * side_h / canvas_height_)), 0, side_h - 1),
          std::max(kMinCropDimension, static_cast<int>(std::llround(static_cast<double>(crop_request.rect.w) * side_w / canvas_width_))),
          std::max(kMinCropDimension, static_cast<int>(std::llround(static_cast<double>(crop_request.rect.h) * side_h / canvas_height_))),
      };
    }

    mapped.w = std::min(mapped.w, side_w - mapped.x);
    mapped.h = std::min(mapped.h, side_h - mapped.y);

    if (mapped.w < kMinCropDimension || mapped.h < kMinCropDimension) {
      return result;
    }

    const CropState previous = video_filter_state::current_crop_from_history(crop_history_[side]);

    const CropState composed_state = video_filter_state::map_display_rect_to_crop_space({mapped.x, mapped.y, mapped.w, mapped.h}, side_w, side_h, previous, crop_space.first, crop_space.second);

    if (composed_state.rect.w < kMinCropDimension || composed_state.rect.h < kMinCropDimension) {
      return result;
    }

    result.valid = true;
    result.mapped = mapped;
    result.composed = {composed_state.rect.x, composed_state.rect.y, composed_state.rect.w, composed_state.rect.h};

    return result;
  };

  std::vector<Side> affected;

  auto commit_crop_for_side = [&](const Side& side, const PreparedSideCrop& prepared) {
    const CropState next{{prepared.composed.x, prepared.composed.y, prepared.composed.w, prepared.composed.h}, true};

    if (!push_crop_state_to_side(side, next)) {
      return false;
    }

    affected.push_back(side);
    return true;
  };

  bool crop_changed = false;

  if (crop_request.clear_requested) {
    return undo_last_crop_operation();
  } else if (crop_request.valid) {
    const bool apply_both = crop_targets.apply_to_left && crop_targets.apply_to_right;

    const auto geometry_for = [&](const Side& side) {
      const auto it = video_filterers_.find(side);

      return it != video_filterers_.end() ? it->second->crop_geometry() : VideoFilterer::CropGeometry{};
    };

    const auto left_geometry = geometry_for(resolved_left_side);
    const auto right_geometry = geometry_for(resolved_right_side);

    if ((crop_targets.apply_to_left && !left_geometry.interactive_supported) || (crop_targets.apply_to_right && !right_geometry.interactive_supported)) {
      if (crop_request.apply_left && crop_request.apply_right) {
        display_->notify_user("Cannot apply crop: post-filters change spatial coordinates");
      } else if (crop_request.apply_left) {
        display_->notify_user("Cannot crop left: post-filters change spatial coordinates");
      } else {
        display_->notify_user("Cannot crop right: post-filters change spatial coordinates");
      }

      return false;
    }

    const PreparedSideCrop left_prep = crop_targets.apply_to_left ? prepare_crop_for_side(resolved_left_side, left_geometry) : PreparedSideCrop{};
    const PreparedSideCrop right_prep = crop_targets.apply_to_right ? prepare_crop_for_side(resolved_right_side, right_geometry) : PreparedSideCrop{};

    if (apply_both) {
      if (!left_prep.valid || !right_prep.valid) {
        if (left_prep.no_content_intersection || right_prep.no_content_intersection) {
          display_->notify_user("Crop selection does not intersect content on both sides");
        }
      } else {
        crop_changed = commit_crop_for_side(resolved_left_side, left_prep) || crop_changed;
        crop_changed = commit_crop_for_side(resolved_right_side, right_prep) || crop_changed;
      }
    } else {
      if (crop_targets.apply_to_left) {
        if (!left_prep.valid) {
          if (left_prep.no_content_intersection && config_.conversion_fit == ConversionFit::Native) {
            display_->notify_user(string_sprintf("Crop selection does not intersect %s content", resolved_left_side.to_string().c_str()));
          }
        } else {
          crop_changed = commit_crop_for_side(resolved_left_side, left_prep) || crop_changed;
        }
      }

      if (crop_targets.apply_to_right) {
        if (!right_prep.valid) {
          if (right_prep.no_content_intersection && config_.conversion_fit == ConversionFit::Native) {
            display_->notify_user(string_sprintf("Crop selection does not intersect %s content", resolved_right_side.to_string().c_str()));
          }
        } else {
          crop_changed = commit_crop_for_side(resolved_right_side, right_prep) || crop_changed;
        }
      }
    }
  }

  if (!crop_changed) {
    return false;
  }

  record_crop_operation(affected);
  scope_update_state_.reset();
  invalidate_native_hdr_scope();

  return true;
}

bool VideoCompare::push_crop_state_to_side(const Side& dest, const CropState& source) {
  CropState next;

  if (!video_filter_state::record_crop_if_changed(crop_history_[dest], video_filterers_.at(dest)->crop_state(), source, next)) {
    return false;
  }

  return video_filterers_.at(dest)->set_crop_state(next);
}

bool VideoCompare::pop_crop_state_from_side(const Side& dest) {
  auto& history = crop_history_[dest];

  if (history.empty()) {
    return false;
  }

  history.pop_back();

  return video_filterers_.at(dest)->set_crop_state(video_filter_state::current_crop_from_history(history));
}

void VideoCompare::record_crop_operation(std::vector<Side> sides) {
  if (!sides.empty()) {
    crop_operations_.push_back(std::move(sides));
  }
}

bool VideoCompare::undo_last_crop_operation() {
  if (crop_operations_.empty()) {
    return false;
  }

  const std::vector<Side> sides = crop_operations_.back();
  crop_operations_.pop_back();

  bool changed = false;

  for (const Side& side : sides) {
    changed = pop_crop_state_from_side(side) || changed;
  }

  if (changed) {
    scope_update_state_.reset();
    invalidate_native_hdr_scope();
  }

  return changed;
}

bool VideoCompare::handle_pending_crop_copy() {
  const PendingCropCopy pending = display_->get_and_clear_pending_crop_copy();

  if (pending.request == CropCopyRequest::None) {
    return false;
  }

  const video_filter_state::CropCopyPlan plan = video_filter_state::resolve_crop_copy(pending.request, pending.swap_left_right, pending.right_target_index, right_video_info_.size());
  if (!plan.valid) {
    return false;
  }

  const Side source_side = plan.source_is_left ? LEFT : Side::Right(plan.source_right_index);

  if (video_filterers_.find(source_side) == video_filterers_.end()) {
    return false;
  }

  const CropState source = video_filterers_.at(source_side)->crop_state();
  const auto source_space = video_filterers_.at(source_side)->crop_geometry().crop_space;

  std::vector<Side> destinations;

  if (plan.dest_is_left) {
    destinations.push_back(LEFT);
  }

  if (plan.copy_to_all_rights) {
    for (const auto& pair : video_filterers_) {
      if (pair.first.is_right()) {
        destinations.push_back(pair.first);
      }
    }
  } else if (!plan.dest_is_left) {
    destinations.push_back(Side::Right(plan.dest_right_index));
  }

  std::vector<Side> affected;

  for (const Side& dest : destinations) {
    if (video_filterers_.find(dest) == video_filterers_.end()) {
      continue;
    }

    const auto dest_space = video_filterers_.at(dest)->crop_geometry().crop_space;
    const CropState mapped = video_filter_state::map_crop_state(source, source_space.first, source_space.second, dest_space.first, dest_space.second);

    if (push_crop_state_to_side(dest, mapped)) {
      affected.push_back(dest);
    }
  }

  if (affected.empty()) {
    return false;
  }

  if (pending.request == CropCopyRequest::LeftToAllRights) {
    display_->notify_user("Copied left crop to all right videos");
  } else {
    display_->notify_user("Copied right crop to left");
  }

  record_crop_operation(affected);
  scope_update_state_.reset();
  invalidate_native_hdr_scope();

  return true;
}

bool VideoCompare::handle_pending_crop_clear() {
  const PendingCropClear pending = display_->get_and_clear_pending_crop_clear();

  if (pending.request == CropClearRequest::None) {
    return false;
  }

  const video_filter_state::CropClearPlan plan = video_filter_state::resolve_crop_clear(pending.request, pending.swap_left_right, pending.right_target_index, right_video_info_.size());
  if (!plan.valid) {
    return false;
  }

  const Side dest = plan.dest_is_left ? LEFT : Side::Right(plan.dest_right_index);

  if (video_filterers_.find(dest) == video_filterers_.end()) {
    return false;
  }
  if (!push_crop_state_to_side(dest, CropState{})) {
    return false;
  }

  if (pending.request == CropClearRequest::VisualLeft) {
    display_->notify_user("Cleared left crop");
  } else {
    display_->notify_user("Cleared right crop");
  }

  record_crop_operation({dest});
  scope_update_state_.reset();
  invalidate_native_hdr_scope();

  return true;
}

std::vector<Side> VideoCompare::consume_filter_changes() {
  std::vector<Side> changed_sides;

  for (const auto& pair : video_filterers_) {
    if (pair.second->consume_filter_change()) {
      changed_sides.push_back(pair.first);
    }
  }

  return changed_sides;
}

void VideoCompare::dump_debug_info(const int frame_number, const int64_t effective_right_time_shift, const int average_refresh_time) {
  std::cout << "FRAME: " << frame_number << std::endl;
  std::cout << "keep_running()=" << keep_running() << std::endl;
  std::cout << "has_exception()=" << exception_holder_.has_exception() << std::endl;
  std::cout << "seeking=" << seeking_ << std::endl;
  std::cout << "effective_right_time_shift=" << effective_right_time_shift << std::endl;
  std::cout << "single_decoder_mode=" << single_decoder_mode_ << std::endl;
  std::cout << "average_refresh_time=" << average_refresh_time << std::endl;
  std::cout << "active_right_index=" << active_right_index_ << std::endl;

  for (const auto& pair : packet_queues_) {
    std::cout << pair.first.to_string() << " packet demuxer: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }

  for (const auto& pair : decoded_frame_queues_) {
    std::cout << pair.first.to_string() << " decoder: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }

  for (const auto& pair : filtered_frame_queues_) {
    std::cout << pair.first.to_string() << " filterer: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }

  for (const auto& pair : converted_frame_queues_) {
    std::cout << pair.first.to_string() << " format converter: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }

  for (const auto& pair : media_frame_detection_states_) {
    const MediaFrameCardinality cardinality = pair.second.cardinality();
    std::cout << pair.first.to_string() << " media frame cardinality: " << (cardinality == MediaFrameCardinality::Unknown ? "Unknown" : (cardinality == MediaFrameCardinality::SingleFrame ? "SingleFrame" : "MultiFrame")) << std::endl;
  }

  std::cout << "all_are_idle()=" << ready_to_seek_.all_are_idle() << std::endl;

  std::cout << "--------------------------------------------------" << std::endl;
}

struct SideState {
  SideState(const Side& side, const Demuxer* demuxer, AVRational multiplier)
      : side_(side), start_time_(demuxer->video_start_time() * AV_TIME_TO_SEC), timestamp_tick_us_(playback_timing::comparison_tick_us(av_rescale_q(1, demuxer->time_base(), AV_R_MICROSECONDS), multiplier)), frame_duration_deque_(8) {
    if (start_time_ > 0) {
      sa_log_info(side, string_sprintf("Video has a start time of %s - timestamps will be shifted so they start at zero!", format_position(start_time_, true).c_str()));
    }
  }

  const Side side_;

  const float start_time_;
  const int64_t timestamp_tick_us_;
  const SideState* finer_seek_clock_{nullptr};

  // The average spans N intervals, but only its two endpoints contribute rounding error.
  uint64_t cadence_error_us() const { return timestamp_tick_us_ / std::max<int64_t>(1, frame_duration_deque_.size()); }

  bool same_cadence(const SideState& other) const { return playback_timing::pts_distance(delta_pts_, other.delta_pts_) <= cadence_error_us() + other.cadence_error_us(); }

  std::deque<AVFrameUniquePtr> frames_;
  AVFrameUniquePtr frame_{nullptr, avframe_deleter};

  int64_t first_pts_ = INT64_MIN;
  int64_t pts_ = 0;
  int64_t delta_pts_ = 0;
  int32_t previous_decoded_picture_number_ = -1;
  int32_t decoded_picture_number_ = 0;
  int64_t effective_time_shift_ = 0;

  sorted_flat_deque<int64_t> frame_duration_deque_;

  int last_filter_generation_ = -1;
  std::string last_filter_description_;
};

static void restore_after_failed_seek(const SideState& state, Demuxer& demuxer, VideoFilterer& filter, bool shared_right, bool rebuild) {
  const int64_t pts = state.frames_.empty() ? AV_NOPTS_VALUE : state.frames_.front()->pts;
  const float position = state.start_time_ + (pts == AV_NOPTS_VALUE ? 0 : pts * AV_TIME_TO_SEC);

  if (!shared_right && !demuxer.seek(position, true)) {
    throw std::runtime_error("Unable to restore playback position for " + state.side_.to_string());
  }

  // A new crop needs the held picture again. Otherwise keep history and suppress duplicates.
  filter.discard_through(rebuild && pts != AV_NOPTS_VALUE ? pts - 1 : pts);
}

void VideoCompare::compare() {
  try {
#ifdef _DEBUG
    std::string previous_state;
#endif

    // Create SideState for all videos
    std::map<Side, SideState> side_states;

    for (const auto& pair : demuxers_) {
      const Side& side = pair.first;
      const auto& demuxer = pair.second;

      side_states.emplace(std::piecewise_construct, std::forward_as_tuple(side), std::forward_as_tuple(side, demuxer.get(), side.is_right() ? time_shift_.multiplier : AVRational{1, 1}));
    }

    SideState& left = side_states.at(LEFT);

    // Use active right video
    Side active_right = Side::Right(active_right_index_);
    SideState* right_ptr = &side_states.at(active_right);

    // The automatic fps filter generates exact frame times rounded to microseconds.
    const auto seek_tick_us = [&](const SideState& state) { return video_filterers_.at(state.side_)->has_fps_filter() ? int64_t{1} : state.timestamp_tick_us_; };

    // A frame shift can change which inputs share a clock. Two shifted
    // rights may still match each other when neither matches the left.
    const auto finer_seek_clock = [&](const SideState& state, int64_t shift) {
      const auto rate = video_filterers_.at(state.side_)->comparison_frame_rate();
      const SideState* finer = nullptr;

      for (const auto& peer : side_states) {
        const int64_t offset = state.side_.is_right() == peer.first.is_right() ? 0 : shift;

        if (seek_tick_us(peer.second) < seek_tick_us(finer ? *finer : state) && playback_seek::same_frame_grid(rate, video_filterers_.at(peer.first)->comparison_frame_rate(), offset)) {
          finer = &peer.second;
        }
      }

      return finer;
    };

    // With multiple rights, advancing one frame on every input sets a
    // minimum step equal to the slowest input's period. Match each faster
    // input to that same clock, independent of which right is visible.
    const bool multiple_rights = side_states.size() > 2;

    const auto sync_reference = [&]() -> SideState& {
      if (!multiple_rights) {
        return left;
      }

      // Keep input order for indistinguishable periods. Switching clocks on
      // alternating long and short ticks systematically shortens playback.
      auto* reference = &left;

      for (auto& pair : side_states) {
        auto& candidate = pair.second;

        if (candidate.delta_pts_ > reference->delta_pts_ && !candidate.same_cadence(*reference)) {
          reference = &candidate;
        }
      }

      return *reference;
    };

    bool holding_nearest_frames = false;

    const auto aligned = [&](const SideState& reference, const SideState& other) {
      // Each input already chose its closest picture. Playback catch-up can
      // skip those pictures at different or variable rates, even while paused.
      if (holding_nearest_frames) {
        return true;
      }

      // Once equal-rate inputs have landed, keep the two-input tolerance.
      // Repeating the midpoint choice on rounded timestamps can skip a frame.
      if (!multiple_rights || (reference.decoded_picture_number_ > 1 && other.decoded_picture_number_ > 1 && reference.same_cadence(other))) {
        return playback_timing::is_in_sync(reference.pts_, other.pts_, reference.delta_pts_, other.delta_pts_);
      }

      // During initial catch-up the same right picture can round to opposite
      // sides of the midpoint. Use the finer timestamp only for matching clocks.
      const auto* sample = &other;

      if (reference.side_.is_left() && reference.decoded_picture_number_ <= 1 && other.side_.is_right()) {
        for (const auto& pair : side_states) {
          const auto& peer = pair.second;

          if (peer.side_.is_right() && peer.timestamp_tick_us_ < sample->timestamp_tick_us_ && playback_timing::pts_distance(peer.pts_, other.pts_) <= static_cast<uint64_t>((peer.timestamp_tick_us_ + other.timestamp_tick_us_) / 2) &&
              peer.same_cadence(other)) {
            sample = &peer;
          }
        }
      }

      if (reference.decoded_picture_number_ <= 1 && other.decoded_picture_number_ <= 1) {
        return playback_timing::within_half_frame(reference.pts_, sample->pts_, sample->delta_pts_);
      }

      return playback_timing::within_half_frame(reference.pts_, sample->pts_, sample->delta_pts_, sample->timestamp_tick_us_, reference.timestamp_tick_us_);
    };

    const auto all_in_sync = [&]() {
      const auto& reference = sync_reference();

      return std::all_of(side_states.begin(), side_states.end(), [&](const auto& pair) { return aligned(reference, pair.second); });
    };

    int frame_offset = 0;

    int64_t static_right_time_shift = time_shift_offset_av_time_;
    int64_t requested_right_time_shift = time_shift_offset_av_time_;

    int forward_navigate_frames = 0;

    bool auto_loop_triggered = false;

    const int max_digits = std::log10(frame_buffer_size_) + 1;
    const std::string frame_offset_format_str = string_sprintf("%%s%%0%dd/%%0%dd%%s", max_digits, max_digits);

    // for refreshing the display only
    Timer display_refresh_timer;
    sorted_flat_deque<uint32_t> refresh_time_deque(8);

    Timer fps_timer;
    uint32_t ui_refreshes = 0;
    uint32_t video_frames = 0;
    std::string previous_frame_combo_tag;
    std::string fps_message = "Gathering stats... hold onto your pixels!";

    bool resyncing = true;
    double next_refresh_at = 0;

    const bool log_event_routing = env_flag_enabled("VIDEO_COMPARE_LOG_EVENT_ROUTING");
    std::unique_ptr<metrics::Jobs> metric_jobs;

    if (config_.metrics.external()) {
      // Only the event thread borrows playback buffers. PixVQA retains
      // its own frame references when a measurement is requested.
      metric_jobs = std::make_unique<metrics::Jobs>(config_, *display_, [&side_states](const Side& side, size_t offset) {
        const auto& state = side_states.at(side);
        const auto& frames = state.frames_;

        return metrics::BufferView{offset < frames.size() ? frames[offset].get() : nullptr, frames.size(), state.pts_, state.delta_pts_, state.timestamp_tick_us_, state.effective_time_shift_};
      });
    }

    for (uint64_t frame_number = 0;; ++frame_number) {
      // Set FPS message if needed
      if (display_->get_show_fps()) {
        display_->set_pending_message(fps_message);
      }

      // Event model:
      // - Only *one* place pumps SDL events (this main loop).
      // - Scope windows may consume events.
      // - Destruction is deferred: scope windows set close_requested_ and are destroyed later by reconcile().
      display_->begin_input_frame();

      SDL_Event event;

      while (SDL_PollEvent(&event)) {
        display_->mark_input_received();

        const uint32_t wid = SDLEventInfo::window_id(event);
        const bool consumed_by_scope = scope_manager_->handle_event(event);

        if (!consumed_by_scope) {
          display_->handle_event(event);
        }

        if (log_event_routing) {
          std::cerr << "[event] type=" << SDLEventInfo::type_name(event.type) << " (" << event.type << ")"
                    << " windowID=" << wid << " -> " << (consumed_by_scope ? "scope" : "display") << std::endl;
        }
      }

      // Handle scope windows
      const SDL_Rect roi = display_->get_visible_roi_in_single_frame_coordinates();
      const ScopeWindow::Roi scope_window_roi{roi.x, roi.y, roi.w, roi.h};

      for (const auto type : ScopeWindow::all_types()) {
        if (display_->get_toggle_scope_window_requested(type)) {
          const bool opened = scope_manager_->request_toggle(type);

          if (opened) {
            // Ensure the main window retains keyboard focus after opening a scope
            display_->focus_main_window();
            scope_update_state_.reset();

            if (config_.native_hdr) {
              invalidate_native_hdr_scope();
            }
          }
        }
      }

      scope_manager_->set_roi(scope_window_roi, static_cast<int>(canvas_width_), static_cast<int>(canvas_height_));
      sync_native_hdr_scope_view(scope_window_roi);
      scope_manager_->reconcile();

      if (scope_manager_->has_fatal_error()) {
        throw std::runtime_error(scope_manager_->fatal_error_message());
      }

      if (scope_manager_->consume_refresh_request()) {
        scope_update_state_.reset();

        if (config_.native_hdr) {
          invalidate_native_hdr_scope();
          scope_manager_->render_native_hdr_waveform_if_needed();
        }
      }

      if (!keep_running()) {
        break;
      }

#ifdef _DEBUG
      if ((frame_number % 100) == 0) {
        dump_debug_info(frame_number, right_ptr->effective_time_shift_, refresh_time_deque.average());
      }
#endif

      const int format_conversion_sws_flags = determine_sws_flags(display_->get_fast_input_alignment());

      // Update active right video index from display and switch if changed
      size_t new_active_index = display_->get_active_right_index();

      if (new_active_index != active_right_index_) {
        active_right_index_ = new_active_index;
        active_right = Side::Right(active_right_index_);

        right_ptr = &side_states.at(active_right);

        keyframe_navigation_.reset_session();

        display_->update_right_video(right_video_info_[active_right].file_name, right_video_info_[active_right].metadata);
        scope_update_state_.reset();

        if (config_.native_hdr) {
          invalidate_native_hdr_scope();
        }
      }

      // Update format converter flags for all videos
      for (auto& pair : format_converters_) {
        pair.second->set_pending_flags(format_conversion_sws_flags);
      }

      // Allow 50 ms of lag without resetting timer (and ticking playback)
      if (display_->get_tick_playback() || (display_->get_possibly_tick_playback() && (timer_->us_until_target() < -50000))) {
        timer_->reset();
      }

      // Seeking repositions every input, including inactive rights. Reject it
      // before applying a crop, changing the time shift or draining any queues.
      if (has_unseekable_input_) {
        display_->reject_seek_requests();
      }

      const int frame_navigation_delta = display_->get_frame_navigation_delta();
      const int keyframe_navigation_delta = display_->get_keyframe_navigation_delta();

      // Normalize delta values to a sane fallback so we can reuse them for seeks/time shifts.
      const int64_t right_delta = playback_timing::normalized_delta(right_ptr->delta_pts_);
      const int64_t left_or_right_delta = (left.delta_pts_ > 0) ? left.delta_pts_ : right_delta;

      // Positive delta means "decode N next frames" (shift+D).
      if (frame_navigation_delta > 0) {
        forward_navigate_frames += frame_navigation_delta;
      }

      const float display_seek_relative = display_->get_seek_relative();
      const auto absolute_seek = display_->get_absolute_seek();

      // A later relative command in this event batch supersedes a click or paste.
      bool seek_from_start = absolute_seek.pts != AV_NOPTS_VALUE && display_seek_relative == 0.0F && frame_navigation_delta >= 0;
      float seek_relative = seek_from_start ? absolute_seek.fraction : display_seek_relative;

      // Negative delta means "seek backward by N frames" (shift+A) using average frame duration.
      if (frame_navigation_delta < 0) {
        seek_relative = playback_navigation::seek_relative_after_backward_navigation(seek_relative, frame_navigation_delta, left_or_right_delta);
        seek_from_start = false;
      }

      bool skip_update = false;

      // handle pending crop request / crop copy / crop clear
      const bool force_seek_current_position = handle_pending_crop_request(active_right) || handle_pending_crop_copy() || handle_pending_crop_clear();

      const int shift_right_frames = display_->get_shift_right_frames();

      const auto make_seek_request = [&](float request_seek_relative, bool request_seek_from_start, bool request_force_seek_current_position, int request_shift_right_frames, int64_t request_unadjusted_static_right_time_shift) {
        playback_seek::SeekRequest request;
        request.seek_relative = request_seek_relative;
        request.seek_from_start = request_seek_from_start;
        request.force_seek_current_position = request_force_seek_current_position;
        request.all_sides_multi_frame = std::all_of(media_frame_detection_states_.cbegin(), media_frame_detection_states_.cend(), [](const auto& kv) { return kv.second.cardinality() == MediaFrameCardinality::MultiFrame; });
        request.shift_right_frames = request_shift_right_frames;

        request.shortest_duration = shortest_duration_;
        request.left_pts = left.pts_;
        request.unadjusted_static_right_time_shift = request_unadjusted_static_right_time_shift;
        request.time_shift_multiplier = time_shift_.multiplier;

        request.left.start_time = left.start_time_;
        request.left.first_pts = left.first_pts_;
        request.left.delta_pts = left.delta_pts_;
        request.left.duration_seconds = demuxers_.at(LEFT)->duration() * AV_TIME_TO_SEC;
        request.left.single_frame = media_frame_detection_states_.at(LEFT).cardinality() == MediaFrameCardinality::SingleFrame;

        for (const auto& pair : side_states) {
          if (!pair.first.is_right()) {
            continue;
          }

          playback_seek::SeekSideInput right_input;
          right_input.start_time = pair.second.start_time_;
          right_input.first_pts = pair.second.first_pts_;
          right_input.delta_pts = pair.second.delta_pts_;
          right_input.duration_seconds = demuxers_.at(pair.first)->duration() * AV_TIME_TO_SEC;
          right_input.single_frame = media_frame_detection_states_.at(pair.first).cardinality() == MediaFrameCardinality::SingleFrame;

          request.rights.push_back(right_input);
        }

        return request;
      };

      if (seek_from_start || display_seek_relative != 0.0F || frame_navigation_delta != 0 || force_seek_current_position || display_->get_play()) {
        keyframe_navigation_.reset_session();
      }

      playback_keyframe::KeyframeNavigationResolve keyframe_resolve;
      playback_seek::SeekRequest keyframe_request;

      const bool keyframe_only_input = frame_navigation_delta == 0 && display_seek_relative == 0.0F && !seek_from_start && shift_right_frames == 0 && !force_seek_current_position;
      Demuxer& left_demuxer = *demuxers_[LEFT];
      Demuxer& active_demuxer = *demuxers_.at(active_right);

      int keyframe_step_direction = 0;

      if (keyframe_only_input && (keyframe_navigation_delta != 0 || keyframe_navigation_.has_pending_steps())) {
        const bool keyframe_gate_in_sync = playback_timing::is_in_sync(left.pts_, right_ptr->pts_, left.delta_pts_, right_ptr->delta_pts_);
        const Side& lagging_side = left.pts_ < right_ptr->pts_ ? LEFT : active_right;

        // Mixed-rate playback can settle against a slower third input outside the pair tolerance.
        // A drained input cannot catch up, even if its reported duration extends farther.
        const bool keyframe_gate_ready = keyframe_gate_in_sync || all_in_sync() || converted_frame_queues_.at(lagging_side)->is_drained();

        const playback_keyframe::KeyframeNavigationBegin nav_begin = keyframe_navigation_.begin_frame(keyframe_navigation_delta, keyframe_gate_ready);
        keyframe_step_direction = nav_begin.direction;

        if (nav_begin.queue_overflow > 0) {
          display_->set_pending_message("Keyframe navigation queue full (32 pending steps)");
        }
      }

      if (keyframe_step_direction != 0) {
        keyframe_request = make_seek_request(0.0F, false, false, 0, requested_right_time_shift);

        const playback_keyframe::DisplayedDemuxerAnchors displayed_anchors = playback_keyframe::displayed_demuxer_anchors(
            playback_keyframe::displayed_frame_at_offset(left.frames_, frame_offset), left_demuxer, playback_keyframe::displayed_frame_at_offset(right_ptr->frames_, frame_offset), active_demuxer);

        keyframe_resolve = keyframe_navigation_.resolve_step(
            keyframe_step_direction,
            left_demuxer,
            active_demuxer,
            keyframe_request,
            active_right_index_,
            displayed_anchors.left_demuxer_seconds,
            displayed_anchors.left_valid,
            displayed_anchors.right_demuxer_seconds,
            displayed_anchors.right_valid);

        if (const char* nav_message = playback_keyframe::keyframe_navigation_message(keyframe_resolve.status)) {
          display_->set_pending_message(nav_message);
        }

        if (keyframe_resolve.status == playback_keyframe::KeyframeNavigationStatus::SeekReady) {
          seek_relative = keyframe_resolve.seek_relative;
          seek_from_start = false;
        }
      }

      const bool keyframe_seek = keyframe_resolve.status == playback_keyframe::KeyframeNavigationStatus::SeekReady;
      const bool physical_seek_required = seek_from_start || (seek_relative != 0.0F) || (shift_right_frames != 0) || force_seek_current_position;

      // Resolve shortcuts before playback can advance the displayed frame.
      if (metric_jobs) {
        metric_jobs->input(active_right_index_, keyframe_seek || physical_seek_required, has_unseekable_input_);
      }

      if (keyframe_seek || physical_seek_required) {
        resyncing = true;

        const int64_t previous_static_shift = static_right_time_shift;

        if (shift_right_frames != 0) {
          keyframe_navigation_.reset_session();
        }

        // Convert each frame shift to microseconds at the rate in effect when requested.
        const auto right_rate = video_filterers_.at(active_right)->comparison_frame_rate();

        const int64_t shift_delta =
            allow_nearest_ && shift_right_frames != 0 ? playback_seek::frame_shift_delta(shift_right_frames, requested_right_time_shift, right_rate, right_delta, right_ptr->cadence_error_us()) : shift_right_frames * right_delta;

        static_right_time_shift = av_sat_add64(requested_right_time_shift, shift_delta);

        ready_to_seek_.reset_all();
        seeking_ = true;

        if (config_.native_hdr) {
          invalidate_native_hdr_scope();
        }

        // drain packet and frame queues
        for (auto& pair : packet_queues_) {
          pair.second->stop();
          pair.second->empty();
        }

        auto empty_frame_queues = [&]() {
          for (auto& pair : decoded_frame_queues_) {
            pair.second->empty();
          }

          for (auto& pair : filtered_frame_queues_) {
            pair.second->empty();
          }

          for (auto& pair : converted_frame_queues_) {
            pair.second->empty();
          }
        };

        while (!ready_to_seek_.all_are_idle()) {
          // A failed worker exits without publishing another ready flag.
          exception_holder_.rethrow_stored_exception();
          empty_frame_queues();
          sleep_for_ms(SLEEP_PERIOD_MS);

#ifdef _DEBUG
          dump_debug_info(frame_number, right_ptr->effective_time_shift_, refresh_time_deque.average());
#endif
        }

        // empty the frame queues one last time
        empty_frame_queues();

        // update decoder mode
        update_decoder_mode(static_right_time_shift);

        // consume filter changes
        consume_filter_changes();

        // reinit filter graphs
        for (auto& pair : video_filterers_) {
          pair.second->discard_through(AV_NOPTS_VALUE);
          pair.second->reinit();
        }

        // Recalculate canvas from the conversion-size policy. Explicit WxH stays fixed;
        // max follows current filterer destinations, as before.
        const auto dims = calculate_canvas_dimensions(config_, video_filterers_);
        const bool dims_changed = (dims.first != canvas_width_) || (dims.second != canvas_height_);

        canvas_width_ = dims.first;
        canvas_height_ = dims.second;

        // Recreate converters/display only when the canvas size changed (same gate as before).
        if (dims_changed) {
          recreate_format_converters(format_conversion_sws_flags);
          display_->reinitialize_video_dimensions(static_cast<unsigned>(canvas_width_), static_cast<unsigned>(canvas_height_));
        }

        playback_seek::SeekRequest seek_request = make_seek_request(seek_relative, seek_from_start, force_seek_current_position, shift_right_frames, static_right_time_shift);

        const playback_seek::SeekPlan seek_plan = playback_seek::plan_seek(seek_request);

        const bool shift_current = shift_right_frames != 0 && !seek_from_start && seek_relative == 0.0F;
        const bool seek_nearest = (seek_from_start || shift_current) && allow_nearest_ && seek_request.all_sides_multi_frame && !force_seek_current_position;

        // A frame shift operates on the displayed pair, including buffered
        // pictures. At different rates, rounding the left PTS again can skip
        // a picture on the active right.
        const auto* shown_left = playback_keyframe::displayed_frame_at_offset(left.frames_, frame_offset);
        const auto* shown_right = playback_keyframe::displayed_frame_at_offset(right_ptr->frames_, frame_offset);

        const int64_t anchor = seek_from_start ? absolute_seek.pts : (shown_left ? shown_left->pts : left.pts_);
        const int64_t target = seek_nearest ? playback_seek::clamp_to_overlap(seek_request, anchor) : AV_NOPTS_VALUE;

        const auto target_pts = [&](const Side& side) {
          if (side.is_left()) {
            return target;
          }

          if (shift_current && target == anchor && shown_right) {
            // Keep equal-rate right inputs together across Tab.
            if (side == active_right || playback_seek::same_frame_grid(right_rate, video_filterers_.at(side)->comparison_frame_rate())) {
              return av_sat_add64(shown_right->pts, shift_delta);
            }
          }

          return av_sat_add64(target, static_right_time_shift);
        };

        bool seek_failed = seek_nearest && target == AV_NOPTS_VALUE;
        size_t right_plan_index = 0;

        constexpr float kKeyframeSnapBias = 1e-3F;
        const bool keyframe_backward_snap = keyframe_seek && seek_relative > 0.0F;
        const bool owner_left = keyframe_seek && keyframe_resolve.candidate_owner == SideType::Left;
        const Side active_right = Side::Right(active_right_index_);

        const auto demuxer_seek_input = [&](Demuxer& demuxer, const Side& side, float target_position, const bool backward) {
          if (keyframe_seek) {
            const bool is_owner = (owner_left && side == LEFT) || (!owner_left && side == active_right);
            const bool ok = is_owner ? demuxer.seek_keyframe_owner(keyframe_resolve.target_demuxer_position) : demuxer.seek_keyframe_preroll(target_position);

            if (!ok) {
              seek_failed = true;
            }

            return ok;
          }

          if (seek_nearest) {
            if (target == AV_NOPTS_VALUE) {
              return false;
            }

            const int64_t pts = target_pts(side);
            const int64_t preroll_pts = video_filterers_.at(side)->seek_preroll_pts(pts);

            if (shift_current || static_right_time_shift != 0 || preroll_pts < pts) {
              target_position = av_sat_add64(demuxer.video_start_time(), preroll_pts) * AV_TIME_TO_SEC;
            }
          }

          const bool ok = demuxer.seek(target_position, backward);

          if (!ok) {
            seek_failed = true;
          }

          return ok;
        };

        right_plan_index = 0;

        for (auto& pair : side_states) {
          const Side& side = pair.first;

          if (side.is_right()) {
            const playback_seek::RightSeekTarget& right_target = seek_plan.rights[right_plan_index++];
            const float right_seek_position = keyframe_backward_snap ? right_target.target_position + kKeyframeSnapBias : right_target.target_position;
            const bool right_seek_backward = seek_plan.backward || keyframe_backward_snap;

#ifdef _DEBUG
            std::cout << "SEEK: next_right_position=" << (int)(right_seek_position * 1000) << " (side=" << side.to_string() << "), backward=" << right_seek_backward << std::endl;
#endif

            const bool right_seek_result = demuxer_seek_input(*demuxers_[side], side, right_seek_position, right_seek_backward);

#ifdef _DEBUG
            std::cout << "Right seek result: " << right_seek_result << " - side: " << side.to_string() << std::endl;
#endif
          }
        }

        const float left_plan_position = keyframe_backward_snap ? seek_plan.left_target_position + kKeyframeSnapBias : seek_plan.left_target_position;

        const float left_seek_position = keyframe_seek && !owner_left ? keyframe_resolve.comparison_timeline_position : left_plan_position;
        const bool left_seek_backward = seek_plan.backward || keyframe_backward_snap;

#ifdef _DEBUG
        std::cout << "SEEK: next_left_position=" << (int)(left_seek_position * 1000) << ", backward=" << left_seek_backward << std::endl;
#endif

        const bool left_seek_result = demuxer_seek_input(left_demuxer, LEFT, left_seek_position, left_seek_backward);

#ifdef _DEBUG
        std::cout << "Left seek result: " << left_seek_result << " - side: " << LEFT.to_string() << std::endl;
#endif

        // Frames from the old filter graph may no longer fit the canvas.
        const bool replacement_required = dims_changed || force_seek_current_position;

        if (seek_failed) {
          if (keyframe_seek) {
            keyframe_navigation_.reset_session();
          }

          const std::string seek_fail_message = keyframe_seek ? "Keyframe navigation seek failed" : (seek_plan.backward ? "Unable to seek" : "Unable to seek past end of file");
          display_->set_pending_message(seek_fail_message);

          static_right_time_shift = previous_static_shift;
          update_decoder_mode(static_right_time_shift);

          for (const auto& pair : side_states) {
            const Side& side = pair.first;
            restore_after_failed_seek(pair.second, *demuxers_.at(side), *video_filterers_.at(side), side.is_right() && single_decoder_mode_, replacement_required);
          }
        } else {
          holding_nearest_frames = seek_nearest;
        }

        const bool selecting = !seek_failed && seek_nearest;

        // Only change the filter workers' state while all queues are stopped.
        for (auto& pair : seek_frames_) {
          auto& state = side_states.at(pair.first);

          state.finer_seek_clock_ = selecting ? finer_seek_clock(state, static_right_time_shift) : nullptr;

          // Relative PTS subtract the stream start. Both timestamps can
          // round by half a tick, so allow one tick per input.
          const auto rounding_us = state.finer_seek_clock_ ? seek_tick_us(state) + seek_tick_us(*state.finer_seek_clock_) : 0;
          pair.second.reset(selecting ? target_pts(pair.first) : AV_NOPTS_VALUE, rounding_us);
        }

        seeking_ = false;

        // allow packet and frame queues to receive data again
        for (auto& pair : packet_queues_) {
          pair.second->restart();
        }

        for (auto& pair : decoded_frame_queues_) {
          pair.second->restart();
        }

        for (auto& pair : filtered_frame_queues_) {
          pair.second->restart();
        }

        for (auto& pair : converted_frame_queues_) {
          pair.second->restart();
        }

        auto pop_and_reset = [&](SideState& side_state) {
          converted_frame_queues_[side_state.side_]->pop(side_state.frame_);

          if (side_state.frame_ != nullptr) {
            side_state.pts_ = side_state.frame_->pts;

            if (side_state.side_.is_right()) {
              side_state.effective_time_shift_ = static_right_time_shift + playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, side_state.pts_, true);
              side_state.pts_ -= side_state.effective_time_shift_;
            }

            side_state.previous_decoded_picture_number_ = -1;
            side_state.decoded_picture_number_ = 1;

            if (multiple_rights) {
              // The cadence error bound assumes one continuous span of timestamps.
              side_state.frame_duration_deque_.clear();
            }

            side_state.frames_.clear();
          } else if (replacement_required) {
            throw std::runtime_error("Unable to rebuild frame for " + side_state.side_.to_string());
          } else {
            holding_nearest_frames = false;
#ifdef _DEBUG
            std::cout << "Side state frame is nullptr: " << side_state.side_.to_string() << std::endl;
#endif
          }
        };

        if (!seek_failed || replacement_required) {
          if (metric_jobs) {
            metric_jobs->reset();
          }

          pop_and_reset(left);

          if (!seek_failed) {
            requested_right_time_shift = static_right_time_shift;

            // Keep the two-input seek bias out of the requested offset.
            if (!keyframe_seek && !seek_nearest && !multiple_rights) {
              static_right_time_shift = playback_seek::compute_post_seek_static_right_time_shift(static_right_time_shift);
            }
          }

          for (auto& pair : side_states) {
            if (pair.first.is_right()) {
              pop_and_reset(pair.second);
            }
          }

          if (holding_nearest_frames) {
            for (auto& pair : side_states) {
              auto& state = pair.second;
              const auto* finer = state.finer_seek_clock_;

              if (!finer) {
                continue;
              }

              const int64_t offset = av_sat_sub64(state.effective_time_shift_, finer->effective_time_shift_);

              if (seek_frames_.at(pair.first).take_next(state.frame_->pts, seek_frames_.at(finer->side_), offset)) {
                pop_and_reset(state);
              }
            }
          }

          if (holding_nearest_frames && display_->get_play()) {
            // Decoding a long GOP can take many frame periods. Give the
            // selected comparison its normal display time before advancing.
            timer_->reset();

            const int64_t period = multiple_rights ? sync_reference().delta_pts_ : playback_timing::compute_frame_delay(left.delta_pts_, right_ptr->delta_pts_);
            timer_->shift_target(period / display_->get_playback_speed_factor());
          }

          if (keyframe_seek) {
            const playback_keyframe::KeyframeNavigationStatus landing_status = keyframe_navigation_.verify_landing_from_frames(keyframe_resolve, active_right_index_, left.frame_.get(), left_demuxer, right_ptr->frame_.get(), active_demuxer);

            if (const char* nav_message = playback_keyframe::keyframe_navigation_message(landing_status)) {
              display_->set_pending_message(nav_message);
            }

            if (keyframe_landing_observer_) {
              playback_keyframe::KeyframeNavigationLandingObservation observation;
              observation.candidate_owner = keyframe_resolve.candidate_owner;
              observation.active_right_index = active_right_index_;
              observation.requested_owner_demuxer_seconds = keyframe_resolve.target_demuxer_position;
              observation.requested_comparison_timeline_seconds = keyframe_resolve.comparison_timeline_position;
              observation.verification_status = landing_status;

              const bool landed_on_left = keyframe_resolve.candidate_owner == SideType::Left;

              if (landed_on_left) {
                if (left.frame_ != nullptr && left.frame_->pts != AV_NOPTS_VALUE) {
                  observation.actual_owner_demuxer_seconds = playback_keyframe::avframe_pts_to_demuxer_seconds(left.frame_->pts, left_demuxer.video_start_time_seconds());
                  observation.actual_owner_demuxer_valid = true;
                  observation.actual_comparison_timeline_seconds = observation.actual_owner_demuxer_seconds;
                  observation.actual_comparison_timeline_valid = true;
                }
              } else if (right_ptr->frame_ != nullptr && right_ptr->frame_->pts != AV_NOPTS_VALUE) {
                observation.actual_owner_demuxer_seconds = playback_keyframe::avframe_pts_to_demuxer_seconds(right_ptr->frame_->pts, active_demuxer.video_start_time_seconds());
                observation.actual_owner_demuxer_valid = true;

                const playback_keyframe::MappedPosition mapped =
                    playback_keyframe::comparison_timeline_for_right_demuxer_position(keyframe_request, active_right_index_, observation.actual_owner_demuxer_seconds, static_cast<float>(shortest_duration_));

                if (mapped.ok) {
                  observation.actual_comparison_timeline_seconds = mapped.seconds;
                  observation.actual_comparison_timeline_valid = true;
                }
              }

              keyframe_landing_observer_(observation);
            }
          }

          // After seek, skip fetch/store so a failed next-frame pop cannot null the
          // post-seek frame before it is put back into the display buffer.
          skip_update = true;

          if (config_.native_hdr) {
            invalidate_native_hdr_scope();
          }
        }
      }

      bool store_frames = false;
      bool adjusting = false;
      bool end_of_file = false;

      // keep showing currently displayed frame for another iteration?
      const bool paused_forward_step = !display_->get_play() && forward_navigate_frames > 0;

      skip_update = skip_update || ((timer_->us_until_target() - refresh_time_deque.average()) > 0 && !paused_forward_step);

      const bool fetch_next_frame = display_->get_play() || (forward_navigate_frames > 0);

#ifdef _DEBUG
      const int64_t min_delta = playback_timing::compute_min_delta(left.delta_pts_, right_ptr->delta_pts_);

      const std::string current_state = string_sprintf(
          "left_pts=%5d, left_is_behind=%d, right_pts=%5d, right_is_behind=%d, min_delta=%5d, effective_right_time_shift=%5d",
          left.pts_ / 1000,
          playback_timing::is_behind(left.pts_, right_ptr->pts_, min_delta),
          (right_ptr->pts_ + static_right_time_shift) / 1000,
          playback_timing::is_behind(right_ptr->pts_, left.pts_, min_delta),
          min_delta / 1000,
          right_ptr->effective_time_shift_ / 1000);

      if (current_state != previous_state) {
        std::cout << current_state << std::endl;
      }

      previous_state = current_state;
#endif

      auto pop_frame = [&](SideState& side_state) {
        const bool result = converted_frame_queues_[side_state.side_]->pop(side_state.frame_);

        if (!result) {
          end_of_file = true;
        } else {
          // A seek starts the picture count at one. If it happened before
          // playback, keep using the stream start as the lower seek bound.
          if (side_state.decoded_picture_number_ == 0) {
            side_state.first_pts_ = side_state.frame_->pts;
          }

          side_state.decoded_picture_number_++;

          // Catch-up frames need the same PTS transform as regular playback.
          if (side_state.side_.is_right()) {
            side_state.effective_time_shift_ = static_right_time_shift + playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, side_state.frame_->pts, true);
          }
        }

        return result;
      };

      // PTS values are updated after this pass. Several inputs ahead of
      // the same reference frame must only advance it once.
      auto& reference = sync_reference();
      bool advance_reference = false;

      for (auto& pair : side_states) {
        auto& other = pair.second;

        if (aligned(reference, other)) {
          continue;
        }

        adjusting = true;

        if (other.pts_ < reference.pts_) {
          pop_frame(other);
        } else {
          advance_reference = true;
        }
      }

      if (advance_reference) {
        pop_frame(reference);
      }

      // Only an active timed capture can ask playback to wait for capacity.
      if (metric_jobs && metric_jobs->hold_playback()) {
        skip_update = true;
        timer_->reset();
        SDL_WaitEventTimeout(nullptr, 4);
      }

      // handle regular playback only
      if (!skip_update && display_->get_buffer_play_loop_mode() == Display::Loop::Off) {
        // A pause or failed seek at startup can leave us without a picture to hold.
        if (!adjusting && (fetch_next_frame || left.frames_.empty())) {
          // A stopped queue may still contain frames. Once one input drains,
          // don't keep consuming the longer inputs while waiting at the end.
          bool all_popped = std::none_of(converted_frame_queues_.begin(), converted_frame_queues_.end(), [](const auto& pair) { return pair.second->is_stopped() && pair.second->is_drained(); });

          for (auto& pair : side_states) {
            all_popped = all_popped && pop_frame(pair.second);
          }

          // if any of the videos are not popped, set the frame to nullptr and update the timer
          if (!all_popped) {
            end_of_file = true;

            for (auto& pair : side_states) {
              pair.second.frame_ = nullptr;
            }

            timer_->update();
          } else {
            store_frames = true;
            holding_nearest_frames = false;

            // update timer for regular playback
            if (frame_number > 0) {
              const int64_t play_frame_delay = multiple_rights ? reference.frame_->pts - reference.pts_ - reference.effective_time_shift_
                                                               : playback_timing::compute_frame_delay(left.frame_->pts - left.pts_, right_ptr->frame_->pts - right_ptr->pts_ - right_ptr->effective_time_shift_);

              const float pace_divisor = display_->get_play() ? display_->get_playback_speed_factor() : 1.0f;
              timer_->shift_target(static_cast<int64_t>(play_frame_delay / pace_divisor));
            } else {
              timer_->update();
            }
          }
        } else {
          timer_->reset();
        }
      }

      // for frame-accurate forward navigation, decrement counter when frame is stored in buffer
      if (store_frames && (forward_navigate_frames > 0)) {
        forward_navigate_frames--;
      }

      auto update_frame_timing = [](SideState& side_state, const int64_t& time_shift) {
        if (side_state.frame_ != nullptr) {
          // determine time-shifted PTS (note: new_pts only differs from frame->pts on the right side)
          const int64_t new_pts = side_state.frame_->pts - time_shift;

          if ((side_state.decoded_picture_number_ - side_state.previous_decoded_picture_number_) == 1) {
            // compute the average PTS delta in a rolling-window fashion
            const int64_t last_duration = new_pts - side_state.pts_;
            side_state.frame_duration_deque_.push_back(last_duration);
            side_state.delta_pts_ = side_state.frame_duration_deque_.average();
          }

          if (side_state.delta_pts_ > 0) {
            // use the average PTS delta for frame duration
            ffmpeg::frame_duration(side_state.frame_.get()) = side_state.delta_pts_;

            if (!side_state.frames_.empty() && side_state.frames_.back()->pts == side_state.first_pts_) {
              // update the duration of the first stored frame once the second frame has been decoded
              ffmpeg::frame_duration(side_state.frames_.back().get()) = side_state.delta_pts_;
            }
          } else {
            side_state.delta_pts_ = ffmpeg::frame_duration(side_state.frame_.get());
          }

          side_state.pts_ = new_pts;
          side_state.previous_decoded_picture_number_ = side_state.decoded_picture_number_;
        }
      };

      update_frame_timing(left, 0);

      for (auto& pair : side_states) {
        const Side& side = pair.first;

        if (side.is_right()) {
          SideState& right_state = pair.second;
          update_frame_timing(right_state, right_state.effective_time_shift_);
        }
      }

      auto manage_frame_buffer = [&](SideState& side_state) {
        auto& frame = side_state.frame_;
        auto& frames = side_state.frames_;

        if (store_frames) {
          if (frames.size() >= frame_buffer_size_) {
            frames.pop_back();
          }

          frames.push_front(std::move(frame));
        } else if (frame != nullptr) {
          if (!frames.empty()) {
            frames.front() = std::move(frame);
          } else {
            frames.push_front(std::move(frame));
          }
        }
      };

      manage_frame_buffer(left);

      for (auto& pair : side_states) {
        const Side& side = pair.first;

        if (side.is_right()) {
          SideState& right_state = pair.second;
          manage_frame_buffer(right_state);
        }
      }

      const bool buffer_is_full = left.frames_.size() == frame_buffer_size_ && right_ptr->frames_.size() == frame_buffer_size_;

      // If we're frame-stepping and hit EOF, stop trying to fetch more frames.
      if (end_of_file && (forward_navigate_frames > 0) && !display_->get_play()) {
        forward_navigate_frames = 0;
      }

      const int last_common_frame_index = static_cast<int>(std::min(left.frames_.size(), right_ptr->frames_.size())) - 1;

      frame_offset = playback_navigation::adjusted_frame_offset(frame_offset, display_->get_frame_buffer_offset_delta(), last_common_frame_index);

      if (frame_offset >= 0 && !left.frames_.empty() && !right_ptr->frames_.empty()) {
        const bool is_playback_in_sync = all_in_sync();

        if (metric_jobs) {
          const bool drained =
              metric_jobs->capturing() && is_playback_in_sync && std::any_of(converted_frame_queues_.begin(), converted_frame_queues_.end(), [](const auto& pair) { return pair.second->is_stopped() && pair.second->is_drained(); });
          metric_jobs->update(store_frames, is_playback_in_sync, end_of_file || drained);
        }

        // A faster input can present several pictures within one slower frame.
        // Keep the 10 Hz throttle for startup, seeks and larger discontinuities.
        if (is_playback_in_sync) {
          resyncing = false;
        } else if (store_frames && !resyncing) {
          resyncing = std::any_of(side_states.begin(), side_states.end(), [&](const auto& pair) {
            const auto& other = pair.second;
            const auto period = std::max(reference.delta_pts_, other.delta_pts_);

            return period <= 0 || playback_timing::pts_distance(reference.pts_, other.pts_) > static_cast<uint64_t>(period);
          });
        }

        const bool skip_refresh = !end_of_file && !is_playback_in_sync && (resyncing || !display_->get_play()) && display_refresh_timer.us_until_target() > -RESYNC_UPDATE_RATE_US;

        if (!skip_refresh) {
          const auto& left_frames_ref = !display_->get_swap_left_right() ? left.frames_ : right_ptr->frames_;
          const auto& right_frames_ref = !display_->get_swap_left_right() ? right_ptr->frames_ : left.frames_;

          const auto left_display_frame = left_frames_ref[frame_offset].get();
          const auto right_display_frame = right_frames_ref[frame_offset].get();

          const auto left_state_frame = left.frames_[frame_offset].get();
          const auto right_state_frame = right_ptr->frames_[frame_offset].get();

          const auto comparison_duration = [&]() {
            if (multiple_rights && static_cast<size_t>(frame_offset) < reference.frames_.size()) {
              return ffmpeg::frame_duration(reference.frames_[frame_offset].get());
            }

            return playback_timing::compute_frame_delay(ffmpeg::frame_duration(left.frames_[frame_offset].get()), ffmpeg::frame_duration(right_ptr->frames_[frame_offset].get()));
          };

          auto refresh_from_frame_if_changed = [&](SideState& side_state, const AVFrame* frame) {
            const int frame_filter_generation = FrameMetadata::get_filter_generation(frame);

            // Use filter generation as a cheap dirty bit and skip string work for unchanged frames.
            if (frame_filter_generation < 0 || frame_filter_generation == side_state.last_filter_generation_) {
              return false;
            }

            const std::string frame_filters = FrameMetadata::get_resolved_filters(frame);

            if (frame_filters.empty()) {
              return false;
            }

            refresh_side_filter_metadata(side_state.side_, frame_filters);

            side_state.last_filter_generation_ = frame_filter_generation;
            side_state.last_filter_description_ = frame_filters;

            return true;
          };

          bool metadata_changed = false;
          metadata_changed = refresh_from_frame_if_changed(left, left_state_frame) || metadata_changed;
          metadata_changed = refresh_from_frame_if_changed(*right_ptr, right_state_frame) || metadata_changed;

          // Rebuild metadata overlay only when at least one side's filter metadata actually changed.
          if (metadata_changed) {
            display_->update_metadata(left_video_metadata_, right_video_info_[active_right].metadata);
          }

          // count the number of unique in-sync video frame combinations processed
          if (is_playback_in_sync) {
            const std::string frame_combo_tag = FrameMetadata::require_key(left_display_frame) + "|" + FrameMetadata::require_key(right_display_frame);

            if (frame_combo_tag != previous_frame_combo_tag) {
              video_frames++;
              previous_frame_combo_tag = frame_combo_tag;
            }
          }

          // conditionally refresh display in an attempt to keep up with the target playback speed
          const uint64_t next_refresh_frame_number = lrintf(next_refresh_at);

          if (frame_number >= next_refresh_frame_number) {
            std::string prefix_str, suffix_str;

            // add [] to the current / total browsable string when in sync
            if (fetch_next_frame && is_playback_in_sync) {
              prefix_str = "[";
              suffix_str = "]";
            }

            const std::string current_total_browsable = string_sprintf(frame_offset_format_str.c_str(), prefix_str.c_str(), frame_offset + 1, last_common_frame_index + 1, suffix_str.c_str());

            // conditionally update the display; otherwise, sleep to conserve resources
            display_refresh_timer.update();

            const int64_t frame_duration = comparison_duration();
            const bool display_repaint_gate = display_->possibly_refresh(left_display_frame, right_display_frame, current_total_browsable, frame_duration);

            if (metric_jobs) {
              metric_jobs->displayed(frame_offset, left_display_frame, right_display_frame, frame_duration);
            } else if (display_->metrics_request() == Display::MetricsRequest::Frame) {
              display_->clear_metrics_request();
              display_->print_builtin_metrics(left_display_frame, right_display_frame);
            }

            if (display_repaint_gate) {
              ui_refreshes++;

              if (!config_.native_hdr) {
                const auto scope_sample = ScopeUpdateState::capture(left_display_frame, right_display_frame, scope_window_roi, display_->get_swap_left_right());
                const bool scope_state_changed = scope_update_state_.has_changed(scope_sample);

                if (scope_state_changed) {
                  scope_manager_->submit_jobs(left_display_frame, right_display_frame);
                  scope_manager_->wait_all();

                  scope_update_state_.update(scope_sample);

                  if (scope_manager_->has_fatal_error()) {
                    throw std::runtime_error(scope_manager_->fatal_error_message());
                  }

                  scope_manager_->render_all();
                }
              }

              refresh_time_deque.push_back(-display_refresh_timer.us_until_target());
            } else if (end_of_file || (!adjusting && !fetch_next_frame && display_->get_buffer_play_loop_mode() == Display::Loop::Off)) {
              // SDL wakes on input and leaves it queued for the next dispatch.
              // A static paused window only needs a periodic worker status check.
              const bool static_pause = !fetch_next_frame && !adjusting && display_->get_buffer_play_loop_mode() == Display::Loop::Off && !display_->needs_timer_refresh() && !(config_.native_hdr && scope_manager_->has_any());
              SDL_WaitEventTimeout(nullptr, static_pause ? 40 : 8);
            } else if (!adjusting) {
              wait_for_next_frame(timer_->us_until_target() - refresh_time_deque.average());
            }

            if (config_.native_hdr && scope_manager_->has_any()) {
              service_native_hdr_scope(left_display_frame, right_display_frame, scope_window_roi, forward_navigate_frames, display_repaint_gate);
            }

            // calculate next refresh time dynamically based on target playback speed and current refresh timing
            const double target_time_us = std::max(1000.0, static_cast<double>(frame_duration) / display_->get_playback_speed_factor());
            const double refresh_time_us = static_cast<double>(refresh_time_deque.average());

            next_refresh_at += std::max(1.0 + (frame_number - next_refresh_frame_number), refresh_time_us / target_time_us);
          } else if (config_.native_hdr && scope_manager_->has_any()) {
            service_native_hdr_scope(left_display_frame, right_display_frame, scope_window_roi, forward_navigate_frames, false);
          }

          // An idle iteration already waited until the next render should start.
          // Sleeping again until the presentation deadline would consume the
          // time reserved for drawing that frame.
          const int64_t time_until_final_refresh = timer_->us_until_target();

          if (!skip_update && !adjusting && time_until_final_refresh > 0 && time_until_final_refresh < refresh_time_deque.average()) {
            timer_->wait(time_until_final_refresh);
          } else if (time_until_final_refresh <= 0 && display_->get_buffer_play_loop_mode() != Display::Loop::Off) {
            // auto-adjust current frame during in-buffer playback
            switch (display_->get_buffer_play_loop_mode()) {
              case Display::Loop::ForwardOnly:
                frame_offset = playback_navigation::next_forward_only_offset(frame_offset, last_common_frame_index);
                break;
              case Display::Loop::PingPong: {
                const bool buffer_play_forward = display_->get_buffer_play_forward();
                const playback_navigation::PingPongStep step = playback_navigation::next_ping_pong_step(frame_offset, last_common_frame_index, buffer_play_forward);

                if (step.forward != buffer_play_forward) {
                  display_->toggle_buffer_play_direction();
                }

                frame_offset = step.offset;
                break;
              }
              default:
                break;
            }

            // update timer for accurate in-buffer playback
            timer_->shift_target(comparison_duration() / display_->get_playback_speed_factor());
          }

          // enter in-buffer playback once if buffer is full or EOF reached
          if (auto_loop_mode_ != Display::Loop::Off && !auto_loop_triggered && (buffer_is_full || end_of_file)) {
            display_->set_buffer_play_loop_mode(auto_loop_mode_);

            auto_loop_triggered = true;
          }
        }
      }

      if (last_common_frame_index < 0 && (end_of_file || (!fetch_next_frame && !adjusting))) {
        SDL_WaitEventTimeout(nullptr, 8);
      }

      // Include time spent catching up even when no refresh was attempted.
      const int64_t elapsed_us = -fps_timer.us_until_target();

      if (elapsed_us >= NOMINAL_FPS_UPDATE_RATE_US) {
        const double per_second = static_cast<double>(ONE_SECOND_US) / elapsed_us;
        fps_message = string_sprintf("Video/UI FPS: %.1f/%.1f", video_frames * per_second, ui_refreshes * per_second);

        fps_timer.update();
        video_frames = 0;
        ui_refreshes = 0;
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
  }

  // Quit queues for all videos (left and all right videos)
  quit_all_queues();
}
