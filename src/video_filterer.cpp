#include "video_filterer.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include "ffmpeg.h"
#include "frame_metadata.h"
#include "string_utils.h"
#include "tone_mapping.h"
#include "video_filter_context.h"
#include "video_filter_state.h"
#include "video_filterer_classify.h"
extern "C" {
#include <libavutil/pixdesc.h>
}

static constexpr char VIDEO_FILTER_GROUP_DELIMITER = '|';

static unsigned get_content_light_level_or_zero(const AVFrame* frame) {
  AVFrameSideData* frame_side_data = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);

  if (frame_side_data != nullptr && static_cast<size_t>(frame_side_data->size) >= sizeof(AVContentLightMetadata)) {
    AVContentLightMetadata* cll_metadata = reinterpret_cast<AVContentLightMetadata*>(frame_side_data->data);

    return cll_metadata->MaxCLL;
  }

  return UNSET_PEAK_LUMINANCE;
}

VideoFilterer::VideoFilterer(
    const Side& side,
    const Demuxer* demuxer,
    const VideoDecoder* video_decoder,
    const ToneMapping tone_mapping_mode,
    const ToneMapAlgorithm tone_map_algorithm,
    const float boost_tone,
    const std::string& custom_video_filters,
    const std::string& custom_color_space,
    const std::string& custom_color_range,
    const std::string& custom_color_primaries,
    const std::string& custom_color_trc,
    const VideoFilterContext* video_filter_context,
    const bool disable_auto_filters,
    const bool native_hdr_presentation,
    const hdr_metadata::NativeColorTags* native_color_tags)
    : SideAware(side),
      demuxer_(demuxer),
      comparison_frame_rate_(demuxer->guess_frame_rate()),
      tone_mapping_mode_(tone_mapping_mode),
      tone_map_algorithm_(tone_map_algorithm),
      boost_tone_(boost_tone),
      native_hdr_presentation_(native_hdr_presentation),
      native_color_tags_(native_color_tags ? *native_color_tags : hdr_metadata::NativeColorTags{}),
      check_still_icc_(native_hdr_presentation && hdr_metadata::is_still_jpeg_input(video_decoder->codec()->id, demuxer->format_name())),
      width_(video_decoder->width()),
      height_(video_decoder->height()),
      pixel_format_(video_decoder->pixel_format()),
      color_space_(video_decoder->color_space()),
      color_range_(video_decoder->color_range()),
#if LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(12, 4, 102)
      chroma_location_(video_decoder->codec_context()->chroma_sample_location),
#endif
      sample_aspect_ratio_(video_decoder->sample_aspect_ratio(demuxer_, true)),
      time_base_(demuxer_->time_base()) {
  ScopedLogSide scoped_log_side(side);

  std::vector<std::string> pre_filters;
  std::vector<std::string> post_filters;

  // up to two filter groups are allowed ("pre" and "post"), if only a single group is specified it is assigned to the "post" group
  const std::vector<std::string> custom_filter_groups = string_split(custom_video_filters, VIDEO_FILTER_GROUP_DELIMITER);

  std::string custom_pre_filters, custom_post_filters;

  if (custom_filter_groups.size() == 2 || (custom_filter_groups.size() == 1 && custom_video_filters.back() == VIDEO_FILTER_GROUP_DELIMITER)) {
    custom_pre_filters = custom_filter_groups[0];

    if (custom_filter_groups.size() > 1) {
      custom_post_filters = custom_filter_groups[1];
    }
  } else if (custom_filter_groups.size() == 1) {
    custom_post_filters = custom_filter_groups[0];
  } else if (custom_filter_groups.size() > 2) {
    throw std::runtime_error("No more than 2 filter groups supported");
  }

  // custom pre-filtering can for example be used to override the color space, primaries and trc settings in case of incorrect metadata before any tone-mapping is performed
  // for example: 'setparams=colorspace=bt709|' (if not post-filtering is desired)
  if (!custom_pre_filters.empty()) {
    pre_filters.push_back(custom_pre_filters);
  }

  const auto field_order = video_decoder->codec_context()->field_order;
  const bool auto_deinterlace = !disable_auto_filters && field_order != AV_FIELD_PROGRESSIVE && field_order != AV_FIELD_UNKNOWN;

  if (!disable_auto_filters) {
    if (auto_deinterlace) {
      pre_filters.push_back("bwdif");
      comparison_frame_rate_ = av_mul_q(comparison_frame_rate_, AVRational{2, 1});
    }

    const AVRational max_other_frame_rate = video_filter_context->get_max_frame_rate_excluding(side);

    // stretch to display aspect ratio
    if (video_decoder->is_anamorphic(demuxer_)) {
      if (sample_aspect_ratio_.num > sample_aspect_ratio_.den) {
        pre_filters.push_back("scale=iw*sar:ih");
      } else {
        pre_filters.push_back("scale=iw:ih/sar");
      }
    }

    // harmonize the frame rate to the most frames per second
    if (av_q2d(comparison_frame_rate_) < (av_q2d(max_other_frame_rate) * 0.9995)) {
      // Round on the comparison timeline. Rounding absolute PTS before
      // subtracting the stream start can shift the cadence and lose a frame.
      // Keep this origin fixed across seeks and graph rebuilds.
      fps_origin_ticks_ = av_rescale_q(demuxer->video_start_time(), AV_R_MICROSECONDS, time_base_);

      // Keep fractional rates exact so the filter clock cannot accumulate drift.
      comparison_frame_rate_ = max_other_frame_rate;
      has_fps_filter_ = true;
      pre_filters.push_back(string_sprintf("fps=%d/%d", max_other_frame_rate.num, max_other_frame_rate.den));
    }

    // rotation
    if (demuxer->rotation() == 90) {
      pre_filters.push_back("transpose=clock");
    } else if (demuxer->rotation() == 270) {
      pre_filters.push_back("transpose=cclock");
    } else if (demuxer->rotation() == 180) {
      pre_filters.push_back("hflip");
      pre_filters.push_back("vflip");
    } else if (demuxer->rotation() != 0) {
      pre_filters.push_back(string_sprintf("rotate=%d*PI/180", demuxer->rotation()));
    }
  }

  dynamic_range_ = video_decoder->infer_dynamic_range(custom_color_trc);

  const bool is_hdr_trc = dynamic_range_ != DynamicRange::Standard;
  const bool must_tonemap = !native_hdr_presentation_ && (tone_mapping_mode == ToneMapping::FullRange || tone_mapping_mode == ToneMapping::Relative || (tone_mapping_mode == ToneMapping::Auto && is_hdr_trc));

  // resolve initial peak luminance
  peak_luminance_nits_ = video_decoder->safe_peak_luminance_nits(dynamic_range_);

  if (!native_hdr_presentation_ && tone_mapping_mode == ToneMapping::Auto && is_hdr_trc) {
    const char* msg;

    if (dynamic_range_ == DynamicRange::PQ) {
      msg = "PQ / SMPTE ST 2084 transfer characteristics (smpte2084)";
    } else if (dynamic_range_ == DynamicRange::HLG) {
      msg = "Hybrid log–gamma transfer characteristics (arib-std-b67)";
    } else {
      msg = "Unknown transfer characteristics";
    }

    log_info(string_sprintf("%s applied; performing HDR color space conversion at an initial %d nits.", msg, peak_luminance_nits_).c_str());
  }

  // Only insert setparams for missing metadata or explicit overrides.
  const bool native_wide_gamut = native_hdr_presentation_ && is_hdr_trc;

  if (native_hdr_presentation_ || !disable_auto_filters || must_tonemap || !custom_color_space.empty() || !custom_color_range.empty() || !custom_color_primaries.empty() || !custom_color_trc.empty()) {
    std::vector<std::string> notes, setparams_options;

    const auto default_colorspace = [&]() -> std::string { return native_color_tags ? av_color_space_name(native_color_tags_.matrix) : (native_wide_gamut ? "bt2020nc" : "bt709"); };
    const auto default_primaries = [&]() -> std::string { return native_color_tags ? av_color_primaries_name(native_color_tags_.primaries) : (native_wide_gamut ? "bt2020" : "bt709"); };

    const auto default_trc = [&]() -> std::string {
      if (native_color_tags) {
        return av_color_transfer_name(native_color_tags_.trc);
      }

      if (native_wide_gamut) {
        return dynamic_range_ == DynamicRange::HLG ? "arib-std-b67" : "smpte2084";
      }

      return "bt709";
    };

    const auto default_range = [&]() -> std::string {
      if (native_color_tags) {
        return av_color_range_name(native_color_tags_.range);
      }

      if (native_hdr_presentation_) {
        return video_decoder->color_range() == AVCOL_RANGE_JPEG ? "pc" : "tv";
      }

      return "tv";
    };

    if ((video_decoder->color_space() == AVCOL_SPC_UNSPECIFIED) || !custom_color_space.empty()) {
      if (!native_hdr_presentation_ && custom_color_space.empty()) {
        notes.push_back("'Color space' (colorspace)");
      }

      setparams_options.push_back("colorspace=" + (custom_color_space.empty() ? default_colorspace() : custom_color_space));
    }

    if ((video_decoder->color_range() == AVCOL_RANGE_UNSPECIFIED) || !custom_color_range.empty()) {
      if (!native_hdr_presentation_ && custom_color_range.empty()) {
        notes.push_back("'Color range' (range)");
      }

      setparams_options.push_back("range=" + (custom_color_range.empty() ? default_range() : custom_color_range));
    }

    if (((native_hdr_presentation_ || must_tonemap) && video_decoder->color_primaries() == AVCOL_PRI_UNSPECIFIED) || !custom_color_primaries.empty()) {
      if (!native_hdr_presentation_ && custom_color_primaries.empty()) {
        notes.push_back("'Color primaries' (color_primaries)");
      }

      setparams_options.push_back("color_primaries=" + (custom_color_primaries.empty() ? default_primaries() : custom_color_primaries));
    }

    if (((native_hdr_presentation_ || must_tonemap) && video_decoder->color_trc() == AVCOL_TRC_UNSPECIFIED) || !custom_color_trc.empty()) {
      if (!native_hdr_presentation_ && custom_color_trc.empty()) {
        notes.push_back("'Transfer characteristics' (color_trc)");
      }

      // Native tags include any override in the canonical spelling used by setparams.
      setparams_options.push_back("color_trc=" + (native_color_tags || custom_color_trc.empty() ? default_trc() : custom_color_trc));
    }

    if (!notes.empty()) {
      log_warning(string_sprintf("Metadata is missing for %s; assuming limited range Rec. 709. It is recommended to manually set the missing properties to their correct values.", string_join(notes, ", ").c_str()));
    }

    if (!setparams_options.empty()) {
      pre_filters.push_back(string_sprintf("setparams=%s", string_join(setparams_options, ":").c_str()));
    }
  }

  // tone-mapping
  if (must_tonemap) {
    std::vector<std::string> warnings;

    const bool have_zscale = avfilter_get_by_name("zscale") != nullptr;
    const bool have_tonemap = avfilter_get_by_name("tonemap") != nullptr;

    if (!have_zscale) {
      warnings.push_back("zscale filter missing in libavfilter build");
    }

    if (tone_map_algorithm != ToneMapAlgorithm::Clip && !have_tonemap) {
      warnings.push_back("tonemap filter missing in libavfilter build");
    }

    if (warnings.empty()) {
      const unsigned other_peak_luminance_nits = video_filter_context->get_max_peak_luminance_excluding(side);

      const ToneMapFilterPlan plan = build_hdr_tone_map_filters(tone_mapping_mode, tone_map_algorithm, boost_tone, peak_luminance_nits_, other_peak_luminance_nits, have_zscale, have_tonemap);

      if (plan.post_filters.empty() && tone_map_algorithm != ToneMapAlgorithm::Clip) {
        warnings.push_back("tonemap filter missing in libavfilter build");
      } else {
        inject_auto_peak_nits_ = plan.inject_peak_nits;
        inject_auto_tonemap_peak_ = plan.inject_auto_tonemap_peak;

        for (const std::string& filter : plan.post_filters) {
          post_filters.push_back(filter);
        }
      }
    }

    if (!warnings.empty()) {
      log_warning(string_sprintf("Cannot add tone mapping filters: %s", string_join(warnings, ", ").c_str()));
    }
  }

  if (!custom_post_filters.empty()) {
    post_filters.push_back(custom_post_filters);
  }

  pre_filter_description_ = string_join(pre_filters, ",");
  post_filter_description_ = string_join(post_filters, ",");

  init();

  // Custom filters are fixed for the session. Inspect the configured graph
  // once, before the filter thread can rebuild it for a crop or format change.
  if (!custom_video_filters.empty()) {
    unsupported_seek_filter_ = video_filterer_detail::unsupported_seek_filter(*filter_graph_, has_fps_filter_, auto_deinterlace);
  }
}

VideoFilterer::~VideoFilterer() {
  free();
}

void VideoFilterer::init() {
  next_input_pts_ = AV_NOPTS_VALUE;
  filter_graph_ = avfilter_graph_alloc();

  ffmpeg::check(init_filters());

  filter_generation_.fetch_add(1, std::memory_order_acq_rel);
}

void VideoFilterer::free() {
  avfilter_graph_free(&filter_graph_);
}

void VideoFilterer::reinit() {
  free();
  init();
}

int VideoFilterer::init_filters() {
  AVFilterInOut* outputs = avfilter_inout_alloc();
  AVFilterInOut* inputs = avfilter_inout_alloc();

  int ret = 0;

  if ((outputs == nullptr) || (inputs == nullptr) || (filter_graph_ == nullptr)) {
    ret = AVERROR(ENOMEM);
  } else {
    const int sample_aspect_ratio_den = FFMAX(sample_aspect_ratio_.den, 1);

    std::string args =
#if (LIBAVFILTER_VERSION_INT < AV_VERSION_INT(10, 1, 100))
        string_sprintf("video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d", width_, height_, pixel_format_, time_base_.num, time_base_.den, sample_aspect_ratio_.num, sample_aspect_ratio_den);
#else
        string_sprintf(
            "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:colorspace=%d:range=%d",
            width_,
            height_,
            pixel_format_,
            time_base_.num,
            time_base_.den,
            sample_aspect_ratio_.num,
            sample_aspect_ratio_den,
            color_space_,
            color_range_);
#endif

#if LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(12, 4, 102)
    // Keep chroma siting in the source link so filters can negotiate it on every rebuild.
    args += string_sprintf(":chroma_location=%d", chroma_location_);
#endif

    // buffer video source: the decoded frames go here
    const AVFilter* buffersrc = avfilter_get_by_name("buffer");

    ret = avfilter_graph_create_filter(&buffersrc_ctx_, buffersrc, "in", args.c_str(), nullptr, filter_graph_);
    if (ret < 0) {
      throw ffmpeg::Error{"Cannot create buffer source"};
    }

    // buffer video sink: terminate the filter chain
    const AVFilter* buffersink = avfilter_get_by_name("buffersink");

    ret = avfilter_graph_create_filter(&buffersink_ctx_, buffersink, "out", nullptr, nullptr, filter_graph_);
    if (ret < 0) {
      throw ffmpeg::Error{"Cannot create buffer sink"};
    }

    outputs->name = av_strdup("in");
    outputs->filter_ctx = buffersrc_ctx_;
    outputs->pad_idx = 0;
    outputs->next = nullptr;

    inputs->name = av_strdup("out");
    inputs->filter_ctx = buffersink_ctx_;
    inputs->pad_idx = 0;
    inputs->next = nullptr;

    configured_filters_ = resolved_filter_description();

    if ((ret = avfilter_graph_parse_ptr(filter_graph_, configured_filters_.c_str(), &inputs, &outputs, nullptr)) >= 0) {
      ret = avfilter_graph_config(filter_graph_, nullptr);
    }

    if (ret >= 0) {
      capture_crop_geometry();
    }
  }

  avfilter_inout_free(&inputs);
  avfilter_inout_free(&outputs);

  return ret;
}

bool VideoFilterer::send(AVFrame* decoded_frame) {
  if (decoded_frame != nullptr) {
    if (check_still_icc_ && !warned_still_icc_ && av_frame_get_side_data(decoded_frame, AV_FRAME_DATA_ICC_PROFILE)) {
      log_warning("With --hdr, JPEG images use the resolved color tags (sRGB by default). The embedded ICC profile is ignored. Colors may differ if the profile is not sRGB.");
      warned_still_icc_ = true;
    }

    bool must_reinit = false;

    if (width_ != decoded_frame->width) {
      width_ = decoded_frame->width;
      must_reinit = true;
    }

    if (height_ != decoded_frame->height) {
      height_ = decoded_frame->height;
      must_reinit = true;
    }

    if (pixel_format_ != decoded_frame->format) {
      if (decoded_frame->format == AV_PIX_FMT_NONE) {
        throw ffmpeg::Error{"Decoded frame with invalid pixel format received"};
      }

      pixel_format_ = static_cast<AVPixelFormat>(decoded_frame->format);
      must_reinit = true;
    }

    if (color_space_ != decoded_frame->colorspace) {
      color_space_ = static_cast<AVColorSpace>(decoded_frame->colorspace);
      must_reinit = true;
    }

    if (color_range_ != decoded_frame->color_range) {
      color_range_ = static_cast<AVColorRange>(decoded_frame->color_range);
      must_reinit = true;
    }

#if LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(12, 4, 102)
    if (chroma_location_ != decoded_frame->chroma_location) {
      chroma_location_ = decoded_frame->chroma_location;
      must_reinit = true;
    }
#endif

    if (decoded_frame->sample_aspect_ratio.num > 0 && decoded_frame->sample_aspect_ratio.den > 0) {
      AVRational new_sar = decoded_frame->sample_aspect_ratio;
      av_reduce(&new_sar.num, &new_sar.den, new_sar.num, new_sar.den, MAX_AVRATIONAL_REDUCE);

      if (av_cmp_q(new_sar, sample_aspect_ratio_) != 0) {
        sample_aspect_ratio_ = new_sar;
        must_reinit = true;
      }
    }

    if (dynamic_range_ != DynamicRange::Standard) {
      unsigned max_cll = get_content_light_level_or_zero(decoded_frame);

      if (max_cll != UNSET_PEAK_LUMINANCE) {
        if (tone_mapping_mode_ == ToneMapping::FullRange || tone_mapping_mode_ == ToneMapping::Relative) {
          if (peak_luminance_nits_ != max_cll) {
            log_warning(string_sprintf("MaxCLL metadata (%d) differs from the expected HDR peak luminance (%d).", max_cll, peak_luminance_nits_));
          }
        } else if (tone_mapping_mode_ == ToneMapping::Auto && (peak_luminance_nits_ != max_cll)) {
          log_info(string_sprintf("HDR color space conversion adjusted to %d nits based on MaxCLL metadata.", max_cll).c_str());

          must_reinit = true;
        }

        peak_luminance_nits_ = max_cll;
      }
    }

    if (must_reinit) {
      mark_filter_changed();
      reinit();
    }

    // The right filter can be fed by the left decoder. Its own decoder
    // then has no end timestamp, and may also be flushing during a seek.
    next_input_pts_ = decoded_frame->pts - fps_origin_ticks_ + ffmpeg::frame_duration(decoded_frame);

    if (fps_origin_ticks_ != 0) {
      // Some demuxers end the last packet at the stream duration instead
      // of start + duration. Only correct that exact signature when the
      // missing ticks complete one nominal frame. Never use container EOF.
      if (fps_origin_ticks_ > 0 && next_input_pts_ + fps_origin_ticks_ == demuxer_->stream_duration_ticks()) {
        const AVRational rate = demuxer_->guess_frame_rate();

        if (rate.num > 0 && rate.den > 0 && ffmpeg::frame_duration(decoded_frame) + fps_origin_ticks_ == av_rescale_q(1, av_inv_q(rate), time_base_)) {
          next_input_pts_ = demuxer_->stream_duration_ticks();
        }
      }

      // The decoder may share the frame with another filter. Transfer a
      // private reference to the graph without modifying the shared PTS.
      AVFrame* relative = av_frame_clone(decoded_frame);
      if (relative == nullptr) {
        throw ffmpeg::Error{"Cannot reference frame for frame rate conversion"};
      }

      relative->pts -= fps_origin_ticks_;

      const int ret = av_buffersrc_add_frame_flags(buffersrc_ctx_, relative, 0);

      av_frame_free(&relative);

      return ret >= 0;
    }
  }

  return av_buffersrc_add_frame_flags(buffersrc_ctx_, decoded_frame, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0;
}

void VideoFilterer::close_src() {
  av_buffersrc_close(buffersrc_ctx_, next_input_pts_, AV_BUFFERSRC_FLAG_PUSH);
}

AVRational VideoFilterer::output_frame_rate() const {
  // The fps filter publishes its own rational clock. Unmodified graphs
  // can leave this unset. Validate the estimate against the output PTS.
  const auto filtered = av_buffersink_get_frame_rate(buffersink_ctx_);

  return filtered.num > 0 && filtered.den > 0 ? filtered : demuxer_->guess_frame_rate();
}

int64_t VideoFilterer::seek_preroll_pts(int64_t target_pts) const {
  if (!has_fps_filter_) {
    return target_pts;
  }

  // The fps filter can round a keyframe forward. Start no later than the
  // preceding output tick so both candidates are available at a midpoint.
  const AVRational period = av_inv_q(comparison_frame_rate_);
  const int64_t tick = av_rescale_q_rnd(target_pts, AV_R_MICROSECONDS, period, AV_ROUND_DOWN);

  return av_rescale_q(tick, period, AV_R_MICROSECONDS);
}

bool VideoFilterer::receive(AVFrame* filtered_frame) {
  // Filters such as fps change the time base. Frame duration uses the same
  // units as the output PTS, while legacy packet duration uses the input clock.
  const AVRational output_time_base = av_buffersink_get_time_base(buffersink_ctx_);

  for (;;) {
    const int ret = av_buffersink_get_frame_flags(buffersink_ctx_, filtered_frame, 0);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
      return false;
    }

    ffmpeg::check(ret);

    filtered_frame->pts = av_rescale_q(filtered_frame->pts, output_time_base, AV_R_MICROSECONDS) - (fps_origin_ticks_ == 0 ? demuxer_->video_start_time() : 0);

    if (discard_through_pts_ == AV_NOPTS_VALUE) {
      break;
    }

    if (filtered_frame->pts > discard_through_pts_) {
      discard_through_pts_ = AV_NOPTS_VALUE;
      break;
    }

    av_frame_unref(filtered_frame);
  }

  if (native_hdr_presentation_ && filtered_frame->color_trc == AVCOL_TRC_UNSPECIFIED) {
    // A filter may drop the tag. Restore this input's qualified transfer,
    // rather than letting a mixed session interpret an untagged HLG frame as PQ.
    if (native_color_tags_.trc != AVCOL_TRC_UNSPECIFIED) {
      filtered_frame->color_trc = native_color_tags_.trc;
    } else if (dynamic_range_ == DynamicRange::HLG) {
      filtered_frame->color_trc = AVCOL_TRC_ARIB_STD_B67;
    } else if (dynamic_range_ == DynamicRange::PQ) {
      filtered_frame->color_trc = AVCOL_TRC_SMPTE2084;
    } else {
      filtered_frame->color_trc = AVCOL_TRC_BT709;
    }
  }

  if (native_hdr_presentation_ && filtered_frame->color_primaries == AVCOL_PRI_UNSPECIFIED) {
    filtered_frame->color_primaries = native_color_tags_.primaries != AVCOL_PRI_UNSPECIFIED ? native_color_tags_.primaries : (dynamic_range_ == DynamicRange::Standard ? AVCOL_PRI_BT709 : AVCOL_PRI_BT2020);
  }

  if (native_hdr_presentation_ && filtered_frame->colorspace == AVCOL_SPC_UNSPECIFIED) {
    filtered_frame->colorspace = native_color_tags_.matrix;
  }

  if (native_hdr_presentation_ && filtered_frame->color_range == AVCOL_RANGE_UNSPECIFIED) {
    filtered_frame->color_range = native_color_tags_.range;
  }

#if LIBAVUTIL_VERSION_MAJOR >= 58
  ffmpeg::frame_duration(filtered_frame) = av_rescale_q(ffmpeg::frame_duration(filtered_frame), output_time_base, AV_R_MICROSECONDS);
#else
  ffmpeg::frame_duration(filtered_frame) = av_rescale_q(ffmpeg::frame_duration(filtered_frame), time_base_, AV_R_MICROSECONDS);
#endif

  FrameMetadata::set_filter_generation(filtered_frame, filter_generation_.load(std::memory_order_acquire));
  FrameMetadata::set_resolved_filters(filtered_frame, configured_filters_);

  return true;
}

std::string VideoFilterer::filter_description() const {
  return video_filter_state::compose_filters(pre_filter_description_, post_filter_description_, crop_.rect, crop_.enabled);
}

std::string VideoFilterer::resolved_filter_description() const {
  return resolve_tone_map_filter_description(filter_description(), peak_luminance_nits_, boost_tone_, inject_auto_peak_nits_, inject_auto_tonemap_peak_);
}

size_t VideoFilterer::src_width() const {
  return buffersrc_ctx_->outputs[0]->w;
}

size_t VideoFilterer::src_height() const {
  return buffersrc_ctx_->outputs[0]->h;
}

AVPixelFormat VideoFilterer::src_pixel_format() const {
  return static_cast<AVPixelFormat>(buffersrc_ctx_->outputs[0]->format);
}

size_t VideoFilterer::dest_width() const {
  return crop_geometry().width;
}

size_t VideoFilterer::dest_height() const {
  return crop_geometry().height;
}

AVPixelFormat VideoFilterer::dest_pixel_format() const {
  return static_cast<AVPixelFormat>(buffersink_ctx_->inputs[0]->format);
}

void VideoFilterer::capture_crop_geometry() {
  const int count = video_filter_state::count_linear_filter_instances(pre_filter_description_);
  CropGeometry geometry;
  geometry.width = buffersink_ctx_->inputs[0]->w;
  geometry.height = buffersink_ctx_->inputs[0]->h;
  geometry.crop_space = video_filter_state::crop_space_from_configured_chain(buffersrc_ctx_, buffersink_ctx_, count, width_, height_);
  geometry.interactive_supported = video_filterer_detail::interactive_crop_supported_from_configured_chain(buffersrc_ctx_, buffersink_ctx_, count, crop_.enabled);

  std::lock_guard<std::mutex> lock(crop_mutex_);

  crop_geometry_ = geometry;
}

VideoFilterer::CropGeometry VideoFilterer::crop_geometry() const {
  std::lock_guard<std::mutex> lock(crop_mutex_);

  return crop_geometry_;
}

void VideoFilterer::mark_filter_changed() {
  filter_changed_.store(true, std::memory_order_release);
}

bool VideoFilterer::set_crop_rect(const CropRect* rect) {
  return set_crop_state(video_filter_state::crop_state_from_rect(rect));
}

bool VideoFilterer::set_crop_state(const CropState& state) {
  const CropState next = video_filter_state::copied_crop_state(state);

  std::lock_guard<std::mutex> lock(crop_mutex_);

  if (video_filter_state::crop_states_equal(pending_crop_, next)) {
    return false;
  }

  pending_crop_ = next;

  mark_filter_changed();
  return true;
}

CropState VideoFilterer::crop_state() const {
  std::lock_guard<std::mutex> lock(crop_mutex_);

  return pending_crop_;
}

bool VideoFilterer::consume_filter_change() {
  const bool changed = filter_changed_.exchange(false, std::memory_order_acq_rel);
  if (!changed) {
    return false;
  }

  CropState snapshot;

  {
    std::lock_guard<std::mutex> lock(crop_mutex_);
    snapshot = pending_crop_;
  }

  crop_ = snapshot;

  return true;
}
