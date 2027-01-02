#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include "difference_view.h"

namespace sdr_rgb_difference {

// Each RGB channel is independent, so operate on one contiguous span instead of
// three interleaved streams. This gives the compiler a simple SIMD loop.
template <int Bpc, typename Sample>
void legacy_scanline(const Sample* left, const Sample* right, Sample* dest, const int pixels) {
  constexpr int shift = sizeof(Sample) * 8 - Bpc;
  constexpr int max = (1 << Bpc) - 1;

  for (int i = 0; i < pixels * 3; ++i) {
    const int delta = (left[i] >> shift) - (right[i] >> shift);
    dest[i] = static_cast<Sample>(std::min(max, 2 * std::abs(delta)) << shift);
  }
}

// Prepack the existing adaptive magnitude curves for the whole signed-delta
// range. The row loop needs only the delta and one lookup.
template <int Bpc, typename Sample>
std::vector<Sample> make_delta_lut(const difference_view::Mode mode, const std::vector<uint32_t>& mag_u, const std::vector<uint32_t>& mag_s) {
  constexpr int max = (1 << Bpc) - 1;
  constexpr int mid = max >> 1;
  constexpr int shift = sizeof(Sample) * 8 - Bpc;

  std::vector<Sample> lut(2 * max + 1);
  const bool signed_mode = mode == difference_view::Mode::SignedDiverging;

  for (int delta = 0; delta <= max; ++delta) {
    const uint32_t pos = signed_mode ? mid + mag_s[delta] : mag_u[delta];
    const uint32_t neg = signed_mode ? mid - mag_s[delta] : mag_u[delta];

    lut[max + delta] = static_cast<Sample>(pos << shift);
    lut[max - delta] = static_cast<Sample>(neg << shift);
  }

  return lut;
}

template <int Bpc, typename Sample>
void adaptive_scanline(const Sample* left, const Sample* right, Sample* dest, const int pixels, const Sample* lut) {
  constexpr int shift = sizeof(Sample) * 8 - Bpc;
  constexpr int max = (1 << Bpc) - 1;

  const Sample* zero_delta = lut + max;

  for (int i = 0; i < pixels * 3; ++i) {
    const int delta = (left[i] >> shift) - (right[i] >> shift);
    dest[i] = zero_delta[delta];
  }
}

}  // namespace sdr_rgb_difference
