#include "hdr_difference.h"
#include "hdr_color.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

namespace hdr_difference {
namespace {
using difference_view::Mode;

bool same_pixel(const uint16_t* left, const uint16_t* right, const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc) {
  return left_trc == right_trc && left[0] == right[0] && left[1] == right[1] && left[2] == right[2];
}

// Resolve the transfer tables before walking a row or the P99 sampling grid.
// The scalar pixel API otherwise performs three call_once checks per HDR input.
struct LinearReader {
  AVColorTransferCharacteristic trc;
  AVColorPrimaries primaries;
  float sdr_white_nits;
  const float* lut = hdr_color::hdr_rgb48_linearization_lut(trc);

  std::array<float, 3> operator()(const uint16_t* pixel) const {
    if (!lut) {
      return hdr_color::hdr_rgb48_pixel_to_display_linear_nits(pixel[0], pixel[1], pixel[2], trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, primaries);
    }
    const float r = lut[pixel[0]], g = lut[pixel[1]], b = lut[pixel[2]];
    if (trc == AVCOL_TRC_ARIB_STD_B67) {
      return hdr_color::hlg_relative_rgb_to_display_nits(r, g, b, hdr_color::kHlgReferencePeakNits);
    }
    return {r, g, b};
  }
};

std::array<float, 3> linear_delta_nits(const uint16_t* left, const uint16_t* right, const LinearReader& read_left, const LinearReader& read_right) {
  const auto l = read_left(left);
  const auto r = read_right(right);
  return {l[0] - r[0], l[1] - r[1], l[2] - r[2]};
}

float luminance_delta(const std::array<float, 3>& delta) {
  return hdr_color::bt2020_photometric_luminance_nits(delta[0], delta[1], delta[2]);
}

template <Mode mode>
void write_mapped_row(const uint16_t* left, const uint16_t* right, uint16_t* output, const int pixels,
                      const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc, const Settings& settings) {
  constexpr uint16_t opaque = 0x3c00U;  // 1.0 in binary16.
  constexpr uint16_t zero_delta = mode == Mode::SignedDiverging ? 0x3800U : 0;  // 0.5 or 0.0.
  const float gain = 1.0F / std::max(1.0F, settings.white_delta_nits);
  const auto encode = [gain](const float delta) {
    const float magnitude = std::min(1.0F, std::fabs(delta) * gain);
    if (mode == Mode::SignedDiverging) {
      return hdr_color::float_to_fp16(0.5F + std::copysign(0.5F * std::sqrt(magnitude), delta));
    }
    return hdr_color::float_to_fp16(mode == Mode::AbsSqrt ? std::sqrt(magnitude) : magnitude);
  };

  const LinearReader read_left{left_trc, settings.left_primaries, settings.sdr_white_nits};
  const LinearReader read_right{right_trc, settings.right_primaries, settings.sdr_white_nits};
  for (int x = 0; x < pixels; ++x, left += 3, right += 3, output += 4) {
    output[3] = opaque;
    if (settings.left_primaries == settings.right_primaries && same_pixel(left, right, left_trc, right_trc)) {
      output[0] = output[1] = output[2] = zero_delta;
      continue;
    }
    const auto delta = linear_delta_nits(left, right, read_left, read_right);
    if (settings.luminance_only) {
      output[0] = output[1] = output[2] = encode(luminance_delta(delta));
    } else {
      output[0] = encode(delta[0]);
      output[1] = encode(delta[1]);
      output[2] = encode(delta[2]);
    }
  }
}
}  // namespace

float estimate_white_delta_nits(const AVFrame& left, const AVFrame& right, const AVColorTransferCharacteristic left_trc,
                                const AVColorTransferCharacteristic right_trc, const bool luminance_only, const float sdr_white_nits) {
  constexpr float min_delta_nits = 1.0F;
  constexpr int sample_cols = 256;
  constexpr int sample_rows = 144;
  const int cols = std::min(left.width, sample_cols);
  const int rows = std::min(left.height, sample_rows);
  if (cols <= 0 || rows <= 0) {
    return min_delta_nits;
  }
  // The X sampling grid is shared by every sampled row.
  std::array<int, sample_cols> x_offsets{};
  for (int i = 0; i < cols; ++i) {
    x_offsets[i] = static_cast<int>((static_cast<int64_t>(2 * i + 1) * left.width) / (2 * cols)) * 3;
  }
  const LinearReader read_left{left_trc, left.color_primaries, sdr_white_nits};
  const LinearReader read_right{right_trc, right.color_primaries, sdr_white_nits};
  std::vector<float> magnitudes;
  magnitudes.reserve(static_cast<size_t>(cols) * rows);
  for (int j = 0; j < rows; ++j) {
    const int y = static_cast<int>((static_cast<int64_t>(2 * j + 1) * left.height) / (2 * rows));
    const auto* l = reinterpret_cast<const uint16_t*>(left.data[0] + static_cast<ptrdiff_t>(y) * left.linesize[0]);
    const auto* r = reinterpret_cast<const uint16_t*>(right.data[0] + static_cast<ptrdiff_t>(y) * right.linesize[0]);
    for (int i = 0; i < cols; ++i) {
      const auto* lp = l + x_offsets[i];
      const auto* rp = r + x_offsets[i];
      if (left.color_primaries == right.color_primaries && same_pixel(lp, rp, left_trc, right_trc)) {
        magnitudes.push_back(0.0F);
        continue;
      }
      const auto delta = linear_delta_nits(lp, rp, read_left, read_right);
      magnitudes.push_back(luminance_only ? std::fabs(luminance_delta(delta)) : std::max({std::fabs(delta[0]), std::fabs(delta[1]), std::fabs(delta[2])}));
    }
  }
  const auto p99 = magnitudes.begin() + (magnitudes.size() * 99 - 1) / 100;
  std::nth_element(magnitudes.begin(), p99, magnitudes.end());
  return std::max(min_delta_nits, *p99);
}

Settings settings_for_frames(const AVFrame& left, const AVFrame& right, difference_view::Mode mode, bool luma_only, float sdr_white_nits) {
  return {
      mode,
      luma_only,
      mode == difference_view::Mode::LegacyAbs ? kWhiteDeltaNits : estimate_white_delta_nits(left, right, left.color_trc, right.color_trc, luma_only, sdr_white_nits),
      sdr_white_nits,
      left.color_primaries,
      right.color_primaries,
  };
}

void write_row(const uint16_t* left, const uint16_t* right, uint16_t* output, const int pixels,
               const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc, const Settings& settings) {
  switch (settings.mode) {
    case Mode::LegacyAbs: return write_mapped_row<Mode::LegacyAbs>(left, right, output, pixels, left_trc, right_trc, settings);
    case Mode::AbsLinear: return write_mapped_row<Mode::AbsLinear>(left, right, output, pixels, left_trc, right_trc, settings);
    case Mode::AbsSqrt: return write_mapped_row<Mode::AbsSqrt>(left, right, output, pixels, left_trc, right_trc, settings);
    case Mode::SignedDiverging: return write_mapped_row<Mode::SignedDiverging>(left, right, output, pixels, left_trc, right_trc, settings);
  }
}
}  // namespace hdr_difference
