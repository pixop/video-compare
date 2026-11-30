#include "hdr_color.h"
#include "hdr_difference.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace {
void check(const bool success, const char* description) {
  if (!success) {
    throw std::runtime_error(description);
  }
}

uint16_t pq_sample(const float nits) {
  return static_cast<uint16_t>(std::lround(hdr_color::linear_nits_to_pq_signal(nits) * 65535.0F));
}

void test_pq() {
  const std::array<uint16_t, 6> left{{pq_sample(100), pq_sample(100), pq_sample(100), pq_sample(20), 0, pq_sample(150)}};
  const std::array<uint16_t, 6> right{{pq_sample(100), pq_sample(100), pq_sample(100), 0, 0, 0}};
  std::array<uint16_t, 8> output{};
  std::array<uint16_t, 8> swapped{};
  const auto pq = AVCOL_TRC_SMPTE2084;
  hdr_difference::write_absolute_row(left.data(), right.data(), output.data(), 2, pq, pq, false);
  hdr_difference::write_absolute_row(right.data(), left.data(), swapped.data(), 2, pq, pq, false);
  check(output == swapped, "absolute difference must be symmetric");
  check(output[0] == 0 && output[1] == 0 && output[2] == 0 && output[3] == 0x3c00, "identical pixel must be opaque black");
  check(std::abs(int(output[4]) - int(hdr_color::float_to_fp16(0.2F))) <= 2, "20-nit PQ red difference");
  check(output[5] == 0 && output[6] == 0x3c00 && output[7] == 0x3c00, "blue clips at white without affecting unchanged green");

  hdr_difference::write_absolute_row(left.data(), right.data(), output.data(), 2, pq, pq, true);
  const float expected = (20.0F * 0.2627F + 150.0F * 0.0593F) / 100.0F;
  check(std::abs(int(output[4]) - int(hdr_color::float_to_fp16(expected))) <= 2 && output[4] == output[5] && output[5] == output[6], "BT.2020 linear luminance difference");
}

void test_hlg() {
  // A neutral signal of 0.5 is scene light 1/12. BT.2100's 1000-nit
  // reference gives 1000*(1/12)^1.2 ≈ 50.7 nits.
  const std::array<uint16_t, 3> left{{32768, 32768, 32768}};
  const std::array<uint16_t, 3> right{};
  std::array<uint16_t, 4> output{};
  hdr_difference::write_absolute_row(left.data(), right.data(), output.data(), 1, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_ARIB_STD_B67, true);
  const float expected = 10.0F * std::pow(1.0F / 12.0F, 1.2F);
  check(std::abs(int(output[0]) - int(hdr_color::float_to_fp16(expected))) <= 2 && output[0] == output[1] && output[1] == output[2] && output[3] == 0x3c00,
        "HLG reference-display luminance difference");
}
}  // namespace

int main() {
  try {
    test_pq();
    test_hlg();
    std::puts("test_hdr_difference: OK");
    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}
