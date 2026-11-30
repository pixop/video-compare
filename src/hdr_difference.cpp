#include "hdr_difference.h"
#include "hdr_color.h"
#include <algorithm>
#include <cmath>

namespace hdr_difference {

void write_absolute_row(const uint16_t* left, const uint16_t* right, uint16_t* output, const int pixels,
                        const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc, const bool luminance_only) {
  const auto encode_magnitude = [](const float delta_nits) {
    return hdr_color::float_to_fp16(std::min(1.0F, std::fabs(delta_nits) / kWhiteDeltaNits));
  };
  constexpr uint16_t opaque = 0x3c00U;  // 1.0 in binary16.
  for (int x = 0; x < pixels; ++x, left += 3, right += 3, output += 4) {
    output[3] = opaque;
    if (left_trc == right_trc && left[0] == right[0] && left[1] == right[1] && left[2] == right[2]) {
      output[0] = output[1] = output[2] = 0;
      continue;
    }

    const auto l = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(left[0], left[1], left[2], left_trc);
    const auto r = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(right[0], right[1], right[2], right_trc);
    const float dr = l[0] - r[0];
    const float dg = l[1] - r[1];
    const float db = l[2] - r[2];
    if (luminance_only) {
      output[0] = output[1] = output[2] = encode_magnitude(hdr_color::bt2020_photometric_luminance_nits(dr, dg, db));
    } else {
      output[0] = encode_magnitude(dr);
      output[1] = encode_magnitude(dg);
      output[2] = encode_magnitude(db);
    }
  }
}

}  // namespace hdr_difference
