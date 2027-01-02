#include "demuxer.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include "ffmpeg.h"
#include "keyframe_index_probe.h"
#include "playback_keyframe.h"
#include "string_utils.h"

Demuxer::Demuxer(const Side& side, const std::string& demuxer_name, const std::string& file_name, AVDictionary* demuxer_options, const AVDictionary* decoder_options) : SideAware(side), demuxer_name_(demuxer_name), file_name_(file_name) {
  ScopedLogSide scoped_log_side(side);

  if (demuxer_options != nullptr) {
    av_dict_copy(&demuxer_options_copy_, demuxer_options, 0);
  }

  const AVInputFormat* input_format = nullptr;

  if (!demuxer_name.empty()) {
    input_format = av_find_input_format(demuxer_name.c_str());

    if (input_format == nullptr) {
      throw std::runtime_error(file_name + ": Demuxer '" + demuxer_name + "' not found");
    }
  }

  ffmpeg::check(file_name, avformat_open_input(&format_context_, file_name.c_str(), const_cast<AVInputFormat*>(input_format), &demuxer_options));
  ffmpeg::check_dict_is_empty(demuxer_options, string_sprintf("Demuxer %s", format_name().c_str()));

  // Try to find best stream first
  video_stream_index_ = av_find_best_stream(format_context_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);

  const unsigned int nb_streams_before = format_context_->nb_streams;

  AVDictionary** opts_for_streams = (AVDictionary**)av_calloc(nb_streams_before, sizeof(AVDictionary*));

  // User-specified options are only used if we have a valid video stream index
  if (video_stream_index_ >= 0) {
    av_dict_copy(&opts_for_streams[video_stream_index_], decoder_options, 0);
  }

  // Achtung: avformat_find_stream_info() may modify the copied options
  ffmpeg::check(file_name, avformat_find_stream_info(format_context_, opts_for_streams));

  if (format_context_->nb_streams == 0) {
    throw std::runtime_error(file_name + ": No streams found in container");
  }

  if (video_stream_index_ < 0) {
    // Try manual search for video stream
    for (unsigned int i = 0; i < format_context_->nb_streams; i++) {
      const AVStream* stream = format_context_->streams[i];

      if (stream != nullptr && stream->codecpar != nullptr && stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        video_stream_index_ = i;
        break;
      }
    }

    if (video_stream_index_ < 0) {
      throw std::runtime_error(file_name + ": No video stream found");
    }
  }

  for (unsigned int i = 0; i < nb_streams_before; i++) {
    av_dict_free(&opts_for_streams[i]);
  }

  av_freep(&opts_for_streams);

  // av_read_frame can update stream metadata, including codecpar->codec_id.
  // Keep the original stream identity and clock for probing and playback.
  AVStream* stream = format_context_->streams[video_stream_index_];
  codec_id_ = stream->codecpar->codec_id;
  time_base_ = stream->time_base;
  frame_rate_ = av_guess_frame_rate(format_context_, stream, nullptr);
  stream_duration_ = stream->duration;
  stream_start_ = stream->start_time;

  video_start_time_ = stream_start_ != AV_NOPTS_VALUE ? av_rescale_q(stream_start_, time_base_, AV_R_MICROSECONDS) : container_start_time();
  duration_ = stream_duration_ != AV_NOPTS_VALUE ? av_rescale_q(stream_duration_, time_base_, AV_R_MICROSECONDS) : (format_context_->duration != AV_NOPTS_VALUE ? format_context_->duration : 0);

  // The container duration may include audio before the first video
  // picture. Shifted seeks need the end relative to the video origin.
  if (stream_duration_ == AV_NOPTS_VALUE && duration_ > 0) {
    const int64_t lead_in = av_sat_sub64(video_start_time_, container_start_time());

    if (lead_in > 0 && lead_in < duration_) {
      duration_ -= lead_in;
    }
  }

  // Snapshot before the demux thread starts. Demuxers without an AVIOContext
  // (e.g. image sequences) can implement their own seeking.
  const AVIOContext* io = format_context_->pb;
  unseekable_ = (format_context_->ctx_flags & AVFMTCTX_UNSEEKABLE) != 0 || (io && io->seekable == 0);

  keyframe_navigation_seekable_ = !unseekable_ && io && (io->seekable & AVIO_SEEKABLE_NORMAL) != 0;
}

Demuxer::~Demuxer() {
  av_packet_unref(&seek_packet_);
  close_probe_format_context();
  avformat_close_input(&format_context_);
  av_dict_free(&demuxer_options_copy_);
}

float Demuxer::video_start_time_seconds() const {
  return static_cast<float>(video_start_time()) * AV_TIME_TO_SEC;
}

AVCodecParameters* Demuxer::video_codec_parameters() {
  return format_context_->streams[video_stream_index_]->codecpar;
}

int Demuxer::video_stream_index() const {
  return video_stream_index_;
}

AVRational Demuxer::time_base() const {
  return time_base_;
}

int64_t Demuxer::duration() const {
  return duration_;
}

int64_t Demuxer::container_start_time() const {
  return format_context_->start_time != AV_NOPTS_VALUE ? format_context_->start_time : 0;
}

int64_t Demuxer::video_start_time() const {
  return video_start_time_;
}

int Demuxer::rotation() const {
  double theta = 0;

  AVStream* stream = format_context_->streams[video_stream_index_];

#if LIBAVFORMAT_VERSION_MAJOR >= 62
  const AVPacketSideData* side_data = av_packet_side_data_get(stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);

  // require 9 integers (3x3 matrix) + allow hypothetical padding
  if (side_data != nullptr && side_data->data != nullptr && side_data->size >= int(9 * sizeof(int32_t))) {
    theta = -av_display_rotation_get(reinterpret_cast<const int32_t*>(side_data->data));
  }
#else
  uint8_t* displaymatrix = av_stream_get_side_data(stream, AV_PKT_DATA_DISPLAYMATRIX, nullptr);

  if (displaymatrix != nullptr) {
    theta = -av_display_rotation_get(reinterpret_cast<int32_t*>(displaymatrix));
  }
#endif

  theta -= 360 * floor(theta / 360 + 0.9 / 360);

  return theta;
}

AVRational Demuxer::guess_frame_rate() const {
  return frame_rate_;
}

AVRational Demuxer::sample_aspect_ratio(AVFrame* frame) const {
  AVStream* stream = format_context_->streams[video_stream_index_];

  if (stream == nullptr) {
    return AVRational{0, 1};
  }

  return av_guess_sample_aspect_ratio(format_context_, stream, frame);
}

bool Demuxer::operator()(AVPacket& packet) {
  if (seek_packet_.data != nullptr) {
    av_packet_move_ref(&packet, &seek_packet_);
    return true;
  }

  return av_read_frame(format_context_, &packet) >= 0;
}

bool Demuxer::seek(const float position, const bool backward) {
  ScopedLogSide scoped_log_side(get_side());

  av_packet_unref(&seek_packet_);

  const int64_t seek_target = static_cast<int64_t>(static_cast<double>(position) * AV_TIME_BASE);
  const int flags = backward ? AVSEEK_FLAG_BACKWARD : 0;

  if (!keyframe_navigation_seekable_) {
    return av_seek_frame(format_context_, -1, seek_target, flags) >= 0;
  }

  const int64_t earliest = std::min(video_start_time(), container_start_time()) - AV_TIME_BASE;
  const int64_t tolerance = std::max<int64_t>(1000, static_cast<int64_t>((std::nextafter(position, std::numeric_limits<float>::max()) - position) * AV_TIME_BASE));

  // Keep normal keyframe seeks on the fast path. Some demuxers can land
  // on dependent packets despite not being asked to seek with AVSEEK_FLAG_ANY.
  int64_t step = AV_TIME_BASE / 8;

  if (!backward) {
    const AVRational fps = guess_frame_rate();

    if (fps.num > 0 && fps.den > 0) {
      const int64_t delay = std::max(0, video_codec_parameters()->video_delay);
      step = std::max(step, av_rescale_q(delay + 1, av_inv_q(fps), AV_R_MICROSECONDS));
    }
  }

  int64_t candidate = seek_target;
  bool retry = false;

  for (;;) {
    int result = av_seek_frame(format_context_, -1, candidate, flags);

    if (result < 0 && candidate == earliest) {
      result = av_seek_frame(format_context_, -1, 0, AVSEEK_FLAG_BYTE);
    }

    if (result >= 0) {
      int read_result = av_read_frame(format_context_, &seek_packet_);

      // A seek to the start can reset the timestamp but leave the input at EOF.
      // Rewind both positions once, then apply the usual keyframe checks.
      if (read_result == AVERROR_EOF && !retry && position == video_start_time_seconds()) {
        if (av_seek_frame(format_context_, -1, 0, AVSEEK_FLAG_BYTE) >= 0 && av_seek_frame(format_context_, -1, candidate, flags) >= 0) {
          read_result = av_read_frame(format_context_, &seek_packet_);
        }
      }

      while (read_result >= 0) {
        if (seek_packet_.stream_index == video_stream_index_) {
          const bool keyframe = (seek_packet_.flags & AV_PKT_FLAG_KEY) != 0;

          if (keyframe) {
            const int64_t pts = seek_packet_.pts != AV_NOPTS_VALUE ? seek_packet_.pts : seek_packet_.dts;

            const int64_t pts_us = pts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : av_rescale_q(pts, time_base(), AV_R_MICROSECONDS);

            if (pts_us == AV_NOPTS_VALUE || (backward ? (candidate == earliest || pts_us <= seek_target + tolerance) : pts_us >= seek_target - tolerance)) {
              return true;
            }
          }

          av_packet_unref(&seek_packet_);

          if ((backward && keyframe) || (!backward && !retry)) {
            break;
          }
        } else {
          av_packet_unref(&seek_packet_);
        }

        read_result = av_read_frame(format_context_, &seek_packet_);
      }
    }

    if (candidate == earliest || (!backward && retry)) {
      return false;
    }

    // Search earlier only when needed. A keyframe's DTS may precede its PTS,
    // so a forward seek that misses the target may also need a small backoff.
    retry = true;
    candidate = std::max(earliest, seek_target - step);
    step *= 2;
  }
}

bool Demuxer::seek_keyframe_owner(const float key_demuxer_seconds) {
  constexpr float kOwnerSeekBias = 1e-3F;

  return seek(key_demuxer_seconds + kOwnerSeekBias, true);
}

bool Demuxer::seek_keyframe_preroll(const float target_presentation_seconds) {
  if (!index_navigation_supported()) {
    return false;
  }

  constexpr float kReferenceEpsilon = 1e-4F;
  const playback_keyframe::AdjacentKeyframe prior = adjacent_keyframe(-1, target_presentation_seconds + kReferenceEpsilon);

  constexpr float kPrerollBias = 1e-3F;

  if (prior.status == playback_keyframe::AdjacentKeyframeStatus::AtBoundary) {
    // At the first keyframe there is no earlier index entry to preroll from.
    return seek(target_presentation_seconds + kPrerollBias, true);
  }

  if (prior.status != playback_keyframe::AdjacentKeyframeStatus::Ok) {
    return false;
  }

  return seek(prior.demuxer_position_seconds + kPrerollBias, true);
}

bool Demuxer::ensure_keyframe_index_initialized() {
#if LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(59, 0, 0)
  if (keyframe_index_init_attempted_) {
    return playback_keyframe::libavformat_index_api_available() && playback_keyframe::raw_index_has_keyframes(keyframe_index_snapshot_);
  }

  if (!playback_keyframe::libavformat_index_api_available()) {
    keyframe_index_init_attempted_ = true;
    keyframe_index_snapshot_ = {};
    return false;
  }

  if (!keyframe_navigation_seekable()) {
    keyframe_index_init_attempted_ = true;
    keyframe_index_snapshot_ = {};
    return false;
  }

  if (!ensure_probe_format_context()) {
    return false;
  }

  keyframe_index_init_attempted_ = true;

  // Some demuxers populate their keyframe index only after the first seek.
  const AVStream* stream = probe_format_context_->streams[probe_video_stream_index_];
  const int64_t start = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;

  (void)av_seek_frame(probe_format_context_, probe_video_stream_index_, start, AVSEEK_FLAG_BACKWARD);
  keyframe_index_snapshot_ = playback_keyframe::capture_keyframe_index_snapshot(probe_format_context_, probe_video_stream_index_);

  return playback_keyframe::raw_index_has_keyframes(keyframe_index_snapshot_);
#else
  keyframe_index_init_attempted_ = true;
  keyframe_index_snapshot_ = {};

  return false;
#endif
}

bool Demuxer::index_navigation_supported() {
  return ensure_keyframe_index_initialized();
}

bool Demuxer::probe_context_matches_live() const {
  if (probe_format_context_ == nullptr || format_context_ == nullptr || probe_video_stream_index_ < 0) {
    return false;
  }

  const AVStream* probe = probe_format_context_->streams[probe_video_stream_index_];

  if (probe == nullptr || probe->codecpar == nullptr) {
    return false;
  }

  if (codec_id_ != probe->codecpar->codec_id) {
    return false;
  }

  if (time_base_.num != probe->time_base.num || time_base_.den != probe->time_base.den) {
    return false;
  }

  if (stream_duration_ != AV_NOPTS_VALUE && probe->duration != AV_NOPTS_VALUE && stream_duration_ != probe->duration) {
    return false;
  }

  if (stream_start_ != AV_NOPTS_VALUE && probe->start_time != AV_NOPTS_VALUE && stream_start_ != probe->start_time) {
    return false;
  }

  return true;
}

bool Demuxer::ensure_probe_format_context() {
  if (probe_context_open_ && probe_format_context_ != nullptr && probe_context_matches_live()) {
    return true;
  }

  close_probe_format_context();

  const AVInputFormat* input_format = nullptr;

  if (!demuxer_name_.empty()) {
    input_format = av_find_input_format(demuxer_name_.c_str());
  }

  AVDictionary* probe_options = nullptr;

  if (demuxer_options_copy_ != nullptr) {
    av_dict_copy(&probe_options, demuxer_options_copy_, 0);
  }

  if (avformat_open_input(&probe_format_context_, file_name_.c_str(), const_cast<AVInputFormat*>(input_format), &probe_options) < 0) {
    av_dict_free(&probe_options);
    return false;
  }

  av_dict_free(&probe_options);

  if (avformat_find_stream_info(probe_format_context_, nullptr) < 0) {
    close_probe_format_context();
    return false;
  }

  if (static_cast<unsigned int>(video_stream_index_) >= probe_format_context_->nb_streams) {
    close_probe_format_context();
    return false;
  }

  probe_video_stream_index_ = video_stream_index_;

  probe_context_open_ = probe_context_matches_live();

  if (!probe_context_open_) {
    close_probe_format_context();
  }

  return probe_context_open_;
}

void Demuxer::close_probe_format_context() {
  if (probe_format_context_ != nullptr) {
    avformat_close_input(&probe_format_context_);
  }

  probe_video_stream_index_ = -1;
  probe_context_open_ = false;
}

playback_keyframe::AdjacentKeyframe Demuxer::adjacent_keyframe(const int direction, const float reference_demuxer_seconds) {
  playback_keyframe::AdjacentKeyframe result;

#if LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(59, 0, 0)
  if (!index_navigation_supported() || direction == 0) {
    return result;
  }

  if (!ensure_probe_format_context()) {
    return result;
  }

  if (!playback_keyframe::prepare_adjacent_keyframe_probe(probe_format_context_, probe_video_stream_index_, keyframe_index_snapshot_, direction, reference_demuxer_seconds)) {
    return result;
  }

  return playback_keyframe::find_adjacent_keyframe(keyframe_index_snapshot_, direction, reference_demuxer_seconds);
#else
  (void)direction;
  (void)reference_demuxer_seconds;

  return result;
#endif
}

std::string Demuxer::format_name() const {
  return format_context_->iformat->name;
}

int64_t Demuxer::file_size() {
  return avio_size(format_context_->pb);
}

int64_t Demuxer::bit_rate() {
  // use stream bit rate if available, otherwise use container bit rate
  const int64_t stream_bit_rate = format_context_->streams[video_stream_index_]->codecpar->bit_rate;

  return stream_bit_rate > 0 ? stream_bit_rate : format_context_->bit_rate;
}
