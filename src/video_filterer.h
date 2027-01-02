#pragma once
#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>
#include "core_types.h"
#include "demuxer.h"
#include "hdr_metadata.h"
#include "side_aware.h"
#include "tone_mapping.h"
#include "video_decoder.h"
#include "video_filter_context.h"
#include "video_filter_state.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
}

namespace video_filter_state {

// Output of the pre-filter chain on an already-configured linear graph:
// buffersrc -> [pre-filters] -> [crop?] -> [post-filters] -> buffersink.
// Walks only the pre-filter links, so crop presence and post-filter geometry
// cannot change the result.
inline std::pair<int, int> crop_space_from_configured_chain(AVFilterContext* buffersrc, AVFilterContext* buffersink, const int pre_filter_count, const int fallback_width, const int fallback_height) {
  int width = std::max(1, fallback_width);
  int height = std::max(1, fallback_height);

  if (buffersrc == nullptr || buffersrc->nb_outputs == 0 || buffersrc->outputs[0] == nullptr) {
    return {width, height};
  }

  AVFilterLink* link = buffersrc->outputs[0];
  width = std::max(1, link->w);
  height = std::max(1, link->h);

  for (int i = 0; i < pre_filter_count; ++i) {
    if (link->dst == nullptr || link->dst == buffersink || link->dst->nb_outputs == 0 || link->dst->outputs[0] == nullptr) {
      break;
    }

    link = link->dst->outputs[0];
    width = std::max(1, link->w);
    height = std::max(1, link->h);
  }

  return {width, height};
}

}  // namespace video_filter_state

class VideoFilterer : public SideAware {
 public:
  VideoFilterer(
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
      const bool native_hdr_presentation = false,
      const hdr_metadata::NativeColorTags* native_color_tags = nullptr);
  ~VideoFilterer();

  void init();
  void free();
  void reinit();

  void close_src();

  // Set only while workers are idle. A recovery seek replays the GOP up
  // through the picture that is still in the display buffer.
  void discard_through(int64_t pts) { discard_through_pts_ = pts; }

  bool send(AVFrame* decoded_frame);
  bool receive(AVFrame* filtered_frame);
  AVRational output_frame_rate() const;

  // Fixed comparison clock for seeking, independent of the live filter graph.
  AVRational comparison_frame_rate() const { return comparison_frame_rate_; }
  bool has_fps_filter() const { return has_fps_filter_; }
  const std::string& unsupported_seek_filter() const { return unsupported_seek_filter_; }
  int64_t seek_preroll_pts(int64_t target_pts) const;

  std::string filter_description() const;
  std::string resolved_filter_description() const;

  size_t src_width() const;
  size_t src_height() const;
  AVPixelFormat src_pixel_format() const;
  size_t dest_width() const;
  size_t dest_height() const;
  AVPixelFormat dest_pixel_format() const;

  // The UI can request a crop while the filter thread rebuilds the graph.
  // Keep the output and pre-crop sizes from the same configured graph.
  struct CropGeometry {
    int width{}, height{};
    std::pair<int, int> crop_space;
    bool interactive_supported{};
  };
  CropGeometry crop_geometry() const;

  bool set_crop_rect(const CropRect* rect);
  bool set_crop_state(const CropState& state);
  CropState crop_state() const;
  bool consume_filter_change();

 private:
  int init_filters();
  void capture_crop_geometry();

  void mark_filter_changed();

  const Demuxer* demuxer_;
  AVRational comparison_frame_rate_;
  bool has_fps_filter_{false};
  std::string unsupported_seek_filter_;
  int64_t fps_origin_ticks_{0};
  int64_t next_input_pts_{AV_NOPTS_VALUE};
  int64_t discard_through_pts_{AV_NOPTS_VALUE};

  const ToneMapping tone_mapping_mode_;
  const ToneMapAlgorithm tone_map_algorithm_;
  const float boost_tone_{1.0F};
  const bool native_hdr_presentation_{false};
  const hdr_metadata::NativeColorTags native_color_tags_{};

  const bool check_still_icc_{false};
  bool warned_still_icc_{false};

  std::string pre_filter_description_;
  std::string post_filter_description_;
  std::string configured_filters_;

  int width_;
  int height_;
  AVPixelFormat pixel_format_;
  AVColorSpace color_space_;
  AVColorRange color_range_;
#if LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(12, 4, 102)
  AVChromaLocation chroma_location_;
#endif

  AVRational sample_aspect_ratio_;
  AVRational time_base_;

  AVFilterContext* buffersrc_ctx_;
  AVFilterContext* buffersink_ctx_;
  AVFilterGraph* filter_graph_;

  DynamicRange dynamic_range_;
  unsigned peak_luminance_nits_;
  bool inject_auto_peak_nits_{false};
  bool inject_auto_tonemap_peak_{false};

  CropState crop_{};
  CropState pending_crop_{};
  CropGeometry crop_geometry_;
  mutable std::mutex crop_mutex_;

  std::atomic_bool filter_changed_{false};
  std::atomic<int> filter_generation_{0};
};
