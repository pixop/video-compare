#include "sdr_rgb_difference.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using difference_view::Mode;

template <int Bpc, typename Sample>
bool test_scanlines() {
  constexpr int max = (1 << Bpc) - 1;
  constexpr int mid = max >> 1;
  constexpr int shift = sizeof(Sample) * 8 - Bpc;
  constexpr int width = 129;

  constexpr int n = width * 3;
  constexpr int offset = 3;  // Begin on a pixel but not a SIMD boundary.
  constexpr Sample sentinel = 0xff;

  std::vector<Sample> left(n + offset + 3), right(left.size()), dest(left.size(), sentinel);
  std::vector<uint32_t> mag_u(max + 1), mag_s(max + 1);

  for (const Mode mode : {Mode::LegacyAbs, Mode::AbsLinear, Mode::AbsSqrt, Mode::SignedDiverging}) {
    // Use different valid magnitudes for the signed/unsigned maps so accidentally
    // using the wrong table cannot silently pass. The production shaping is unchanged.
    for (int i = 0; i <= max; ++i) {
      const double scaled = std::min(1.0, i / (max * 0.3));
      const double shape = mode == Mode::AbsLinear ? scaled : std::sqrt(scaled);

      mag_u[i] = static_cast<uint32_t>(std::lround(max * shape));
      mag_s[i] = static_cast<uint32_t>(std::lround(mid * shape));
    }

    const auto lut = mode == Mode::LegacyAbs ? std::vector<Sample>{} : sdr_rgb_difference::make_delta_lut<Bpc, Sample>(mode, mag_u, mag_s);

    // Compare every possible channel pair, with an odd width and SIMD tail.
    for (int base = 0; base < (max + 1) * (max + 1); base += n) {
      for (int i = 0; i < n; ++i) {
        const int pair = (base + i) % ((max + 1) * (max + 1));
        left[offset + i] = static_cast<Sample>(((pair / (max + 1)) << shift) | (i & ((1 << shift) - 1)));
        right[offset + i] = static_cast<Sample>(((pair % (max + 1)) << shift) | ((i + 19) & ((1 << shift) - 1)));
      }

      if (mode == Mode::LegacyAbs) {
        sdr_rgb_difference::legacy_scanline<Bpc>(left.data() + offset, right.data() + offset, dest.data() + offset, width);
      } else {
        sdr_rgb_difference::adaptive_scanline<Bpc>(left.data() + offset, right.data() + offset, dest.data() + offset, width, lut.data());
      }

      for (int i = 0; i < n; ++i) {
        const int delta = (left[offset + i] >> shift) - (right[offset + i] >> shift);
        const int a = std::abs(delta);

        const int want = mode == Mode::LegacyAbs ? std::min(max, 2 * a) : mode == Mode::SignedDiverging ? (delta >= 0 ? mid + mag_s[a] : mid - mag_s[a]) : mag_u[a];

        if (dest[offset + i] != static_cast<Sample>(want << shift)) {
          std::fprintf(
              stderr,
              "SDR RGB difference mismatch: %d bpc mode %d delta %d pair %d sample %d actual %u expected %u magnitude %u LUT %u\n",
              Bpc,
              static_cast<int>(mode),
              delta,
              base,
              i,
              static_cast<unsigned>(dest[offset + i]),
              static_cast<unsigned>(static_cast<Sample>(want << shift)),
              mag_u[a],
              mode == Mode::LegacyAbs ? 0u : static_cast<unsigned>(lut[max + delta]));
          return false;
        }
      }

      if (!std::all_of(dest.begin(), dest.begin() + offset, [=](Sample v) { return v == sentinel; }) || !std::all_of(dest.begin() + offset + n, dest.end(), [=](Sample v) { return v == sentinel; })) {
        std::fputs("SDR RGB difference wrote outside the scanline ROI\n", stderr);
        return false;
      }
    }
  }

  return true;
}

}  // namespace

int main() {
  if (!test_scanlines<8, uint8_t>() || !test_scanlines<10, uint16_t>()) {
    return 1;
  }

  std::puts("SDR RGB difference: bit-exact for all channel pairs");
  return 0;
}
