#pragma once

#include "conversion_geometry.h"
#include "hdr_color.h"
#include "hdr_luminance_waveform.h"
#include <cmath>
#include <cstdint>

extern "C" {
#include <libavutil/pixfmt.h>
}

namespace hdr_luminance_scope_row {

struct SampleBounds {
  int x0{0};
  int y0{0};
  int x1{0};
  int y1{0};
  bool valid{false};
};

SampleBounds sample_bounds_for_horizon(const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int frame_w, int frame_h, int content_w, int content_h);

float hlg_scene_luminance_to_display_nits(float y_scene);

struct RowScanContext {
  const uint8_t* base{nullptr};
  int linesize{0};
  int bounds_x0{0};
  int bounds_x1{0};
  ConversionFit fit{ConversionFit::Stretch};
  int frame_w{0};
  int frame_h{0};
  int content_w{0};
  int content_h{0};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
  const float* rgb_lut{nullptr};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  AVColorPrimaries primaries{AVCOL_PRI_UNSPECIFIED};
};

namespace detail {
constexpr int kHlgLuminanceBatchSize = 128;

inline void hlg_scene_luminance_batch(const float* lut, const uint16_t* pixel, int count, float* luminance) {
  alignas(32) float r[kHlgLuminanceBatchSize], g[kHlgLuminanceBatchSize], b[kHlgLuminanceBatchSize];
  for (int i = 0; i < count; ++i, pixel += 3) {
    r[i] = lut[pixel[0]];
    g[i] = lut[pixel[1]];
    b[i] = lut[pixel[2]];
  }
  for (int i = 0; i < count; ++i) {
    luminance[i] = hdr_color::kBt2020LumaCoeffR * r[i] + hdr_color::kBt2020LumaCoeffG * g[i] + hdr_color::kBt2020LumaCoeffB * b[i];
  }
}
}  // namespace detail

template <typename Visit>
inline void visit_row_display_y_nits(const RowScanContext& ctx, const int row_y, const Visit& visit) {
  const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(row_y) * ctx.linesize);
  if (ctx.trc == AVCOL_TRC_ARIB_STD_B67) {
    alignas(32) float luminance[detail::kHlgLuminanceBatchSize];
    for (int x = ctx.bounds_x0; x < ctx.bounds_x1; x += detail::kHlgLuminanceBatchSize) {
      const int count = std::min(detail::kHlgLuminanceBatchSize, ctx.bounds_x1 - x);
      detail::hlg_scene_luminance_batch(ctx.rgb_lut, row + x * 3, count, luminance);
      for (int i = 0; i < count; ++i) {
        const int sx = x + i;
        if (!hdr_luminance_waveform::is_sampleable_canvas_pixel(ctx.fit, ctx.frame_w, ctx.frame_h, ctx.content_w, ctx.content_h, sx, row_y)) {
          continue;
        }
        visit(sx, hlg_scene_luminance_to_display_nits(luminance[i]));
      }
    }
  } else if (ctx.rgb_lut) {
    const float* lut = ctx.rgb_lut;
    for (int x = ctx.bounds_x0; x < ctx.bounds_x1; ++x) {
      if (!hdr_luminance_waveform::is_sampleable_canvas_pixel(ctx.fit, ctx.frame_w, ctx.frame_h, ctx.content_w, ctx.content_h, x, row_y)) {
        continue;
      }
      const uint16_t* pixel = row + x * 3;
      visit(x, hdr_color::bt2020_photometric_luminance_nits(lut[pixel[0]], lut[pixel[1]], lut[pixel[2]]));
    }
  } else {
    for (int x = ctx.bounds_x0; x < ctx.bounds_x1; ++x) {
      if (!hdr_luminance_waveform::is_sampleable_canvas_pixel(ctx.fit, ctx.frame_w, ctx.frame_h, ctx.content_w, ctx.content_h, x, row_y)) {
        continue;
      }
      const uint16_t* pixel = row + x * 3;
      const auto photometry = hdr_color::hdr_rgb48_pixel_photometry(pixel[0], pixel[1], pixel[2], ctx.trc, hdr_color::kHlgReferencePeakNits, ctx.sdr_white_nits, ctx.primaries);
      visit(x, photometry.y_bt2020_nits);
    }
  }
}

}  // namespace hdr_luminance_scope_row