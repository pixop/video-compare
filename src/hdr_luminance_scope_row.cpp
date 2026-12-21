#include "hdr_luminance_scope_row.h"
#include "conversion_geometry.h"
#include <algorithm>

namespace hdr_luminance_scope_row {

float hlg_scene_luminance_to_display_nits(const float y_scene) {
  const float y_pos = std::max(y_scene, 0.0F);
  const float gain = hdr_color::kHlgReferencePeakNits * std::pow(y_pos, hdr_color::kHlgSystemGamma - 1.0F);
  return gain * y_scene;
}

SampleBounds sample_bounds_for_horizon(const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int frame_w, const int frame_h, const int content_w, const int content_h) {
  SampleBounds b;
  if (!horizon.valid || frame_w <= 0 || frame_h <= 0 || horizon.w <= 0 || horizon.h <= 0) {
    return b;
  }
  // Clip once for every row visitor, including callers with a custom horizon.
  b.x0 = std::max(0, horizon.x);
  b.y0 = std::max(0, horizon.y);
  b.x1 = static_cast<int>(std::min<int64_t>(frame_w, static_cast<int64_t>(horizon.x) + horizon.w));
  b.y1 = static_cast<int>(std::min<int64_t>(frame_h, static_cast<int64_t>(horizon.y) + horizon.h));
  if (fit == ConversionFit::Native && content_w > 0 && content_h > 0) {
    const ContentRect content = content_rect_in_canvas(fit, frame_w, frame_h, content_w, content_h);
    b.x0 = std::max(b.x0, content.x);
    b.y0 = std::max(b.y0, content.y);
    b.x1 = std::min(b.x1, content.x + content.width);
    b.y1 = std::min(b.y1, content.y + content.height);
  }
  b.valid = b.x1 > b.x0 && b.y1 > b.y0;
  return b;
}

}  // namespace hdr_luminance_scope_row