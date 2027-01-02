#include "pixvqa_picture.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}
#include "frame_metadata.h"

namespace pixvqa_ipc {
namespace {

std::string transfer(const AVFrame& frame) {
  switch (frame.color_trc) {
    case AVCOL_TRC_ARIB_STD_B67:
      return "hlg";
    case AVCOL_TRC_SMPTE2084:
      return "pq";
    case AVCOL_TRC_BT709:
      return "bt709";
    case AVCOL_TRC_IEC61966_2_1:
      return "srgb";
    case AVCOL_TRC_SMPTE170M:
      return "smpte170m";
    case AVCOL_TRC_GAMMA22:
      return "gamma22";
    case AVCOL_TRC_GAMMA28:
      return "gamma28";
    case AVCOL_TRC_BT2020_10:
      return "bt2020-10";
    case AVCOL_TRC_BT2020_12:
      return "bt2020-12";
    case AVCOL_TRC_LINEAR:
      return "linear";
    case AVCOL_TRC_UNSPECIFIED:
      // The ordinary SDR pipeline can supply untagged comparison pixels.
      // Never use this default to guess a transfer for wide gamut material.
      return frame.color_primaries == AVCOL_PRI_BT2020 || frame.color_primaries == AVCOL_PRI_SMPTE432 ? "unknown" : "bt709";
    default:
      return "unknown";
  }
}

std::string tag(const char* name) {
  return name ? name : "unknown";
}

}  // namespace

fipc::Picture describe_picture(const AVFrame& frame, ConversionFit fit, const hdr_color::InputSettings& settings, const SDL_Rect* visible) {
  fipc::Picture p;

  const auto content = content_rect_in_canvas(fit, frame.width, frame.height, FrameMetadata::get_original_width(&frame, frame.width), FrameMetadata::get_original_height(&frame, frame.height));
  p.active = {content.x, content.y, content.width, content.height};
  p.nr = p.active;

  if (visible) {
    const SDL_Rect active{content.x, content.y, content.width, content.height};
    SDL_Rect intersection{};

    if (SDL_GetRectIntersection(&active, visible, &intersection)) {
      p.nr = {intersection.x, intersection.y, intersection.w, intersection.h};
    } else {
      p.nr = {};
    }
  }

  p.transfer = transfer(frame);
  p.primaries = !p.hdr() && frame.color_primaries == AVCOL_PRI_UNSPECIFIED ? "bt709" : tag(av_color_primaries_name(frame.color_primaries));

  const auto* source = av_pix_fmt_desc_get(FrameMetadata::source_format(&frame));
  const bool rgb = source && (source->flags & AV_PIX_FMT_FLAG_RGB);

  p.matrix = rgb ? "rgb" : tag(av_color_space_name(frame.colorspace));
  p.source_depth = source ? source->comp[0].depth : 0;

  auto range = FrameMetadata::source_range(&frame);

  if (!p.hdr() && range == AVCOL_RANGE_UNSPECIFIED) {
    range = rgb ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  }

  p.source_range = range == AVCOL_RANGE_JPEG ? "full" : range == AVCOL_RANGE_MPEG ? "limited" : "unknown";

  // A copied YUV range tag describes the input, even after swscale has
  // expanded to packed RGB. Limited RGB needs the explicit --hdr expansion.
  p.rgb_range = (rgb && frame.color_range == AVCOL_RANGE_MPEG) ? "limited" : (p.hdr() && frame.color_range != AVCOL_RANGE_JPEG) ? "unknown" : "full";
  p.rgb_depth = frame.format == AV_PIX_FMT_RGB48LE ? 16 : 8;
  p.applied_gain = settings.gain;
  p.white = settings.levels.sdr_white_nits;
  p.peak = settings.levels.hlg.peak_nits();
  p.gamma = settings.levels.hlg.system_gamma();

  return p;
}

}  // namespace pixvqa_ipc
