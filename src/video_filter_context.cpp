#include "video_filter_context.h"
#include <algorithm>
extern "C" {
#include <libavutil/rational.h>
}

void VideoFilterContext::add(const Side& side, const Demuxer* demuxer, const VideoDecoder* decoder, const std::string& custom_color_trc) {
  videos_[side] = VideoInfo{demuxer, decoder, custom_color_trc};
}

bool VideoFilterContext::is_interlaced(const VideoDecoder* decoder) {
  return decoder->codec_context()->field_order != AV_FIELD_PROGRESSIVE && decoder->codec_context()->field_order != AV_FIELD_UNKNOWN;
}

AVRational VideoFilterContext::get_max_frame_rate_excluding(const Side& side) const {
  AVRational max_frame_rate{0, 1};

  for (const auto& pair : videos_) {
    const Side& other_side = pair.first;

    if (other_side != side) {
      const VideoInfo& info = pair.second;
      AVRational frame_rate = info.demuxer->guess_frame_rate();

      if (frame_rate.num <= 0 || frame_rate.den <= 0) {
        continue;
      }

      // Account for interlacing
      if (is_interlaced(info.decoder)) {
        frame_rate = av_mul_q(frame_rate, AVRational{2, 1});
      }

      if (av_cmp_q(frame_rate, max_frame_rate) > 0) {
        max_frame_rate = frame_rate;
      }
    }
  }

  return max_frame_rate;
}

unsigned VideoFilterContext::get_max_peak_luminance_excluding(const Side& side) const {
  unsigned max_peak_luminance = 0;

  for (const auto& pair : videos_) {
    const Side& other_side = pair.first;

    if (other_side != side) {
      const VideoInfo& info = pair.second;
      const DynamicRange dynamic_range = info.decoder->infer_dynamic_range(info.custom_color_trc);

      const unsigned peak_luminance = info.decoder->safe_peak_luminance_nits(dynamic_range);

      max_peak_luminance = std::max(max_peak_luminance, peak_luminance);
    }
  }

  return max_peak_luminance;
}
