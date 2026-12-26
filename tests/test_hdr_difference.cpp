#include "hdr_color.h"
#include "hdr_difference.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <utility>

extern "C" {
#include <libavutil/frame.h>
}

namespace {
void check(const bool success, const char* description) {
  if (!success) {
    throw std::runtime_error(description);
  }
}

uint16_t pq_sample(const float nits) {
  return static_cast<uint16_t>(std::lround(hdr_color::linear_nits_to_pq_signal(nits) * 65535.0F));
}

using difference_view::Mode;

void test_pq() {
  const std::array<uint16_t, 6> left{{pq_sample(100), pq_sample(100), pq_sample(100), pq_sample(20), 0, pq_sample(150)}};
  const std::array<uint16_t, 6> right{{pq_sample(100), pq_sample(100), pq_sample(100), 0, 0, 0}};
  std::array<uint16_t, 8> output{};
  std::array<uint16_t, 8> swapped{};
  const auto pq = AVCOL_TRC_SMPTE2084;
  hdr_difference::write_row(left.data(), right.data(), output.data(), 2, pq, pq, {});
  hdr_difference::write_row(right.data(), left.data(), swapped.data(), 2, pq, pq, {});
  check(output == swapped, "absolute difference must be symmetric");
  check(output[0] == 0 && output[1] == 0 && output[2] == 0 && output[3] == 0x3c00, "identical pixel must be opaque black");
  check(std::abs(int(output[4]) - int(hdr_color::float_to_fp16(0.2F))) <= 2, "20-nit PQ red difference");
  check(output[5] == 0 && output[6] == 0x3c00 && output[7] == 0x3c00, "blue clips at white without affecting unchanged green");

  hdr_difference::write_row(left.data(), right.data(), output.data(), 2, pq, pq, {Mode::LegacyAbs, true});
  const float expected = (20.0F * 0.2627F + 150.0F * 0.0593F) / 100.0F;
  check(std::abs(int(output[4]) - int(hdr_color::float_to_fp16(expected))) <= 2 && output[4] == output[5] && output[5] == output[6], "BT.2020 linear luminance difference");
}

void test_hlg() {
  // A neutral signal of 0.5 is scene light 1/12. BT.2100's 1000-nit
  // reference gives 1000*(1/12)^1.2 ≈ 50.7 nits.
  const std::array<uint16_t, 3> left{{32768, 32768, 32768}};
  const std::array<uint16_t, 3> right{};
  std::array<uint16_t, 4> output{};
  hdr_difference::write_row(left.data(), right.data(), output.data(), 1, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_ARIB_STD_B67, {Mode::LegacyAbs, true});
  const float expected = 10.0F * std::pow(1.0F / 12.0F, 1.2F);
  check(std::abs(int(output[0]) - int(hdr_color::float_to_fp16(expected))) <= 2 && output[0] == output[1] && output[1] == output[2] && output[3] == 0x3c00,
        "HLG reference-display luminance difference");

  const hdr_color::ReferenceLevels levels{100, hdr_color::HlgReference(600)};
  hdr_difference::write_row(left.data(), right.data(), output.data(), 1, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_SMPTE2084, {Mode::LegacyAbs, true, 100, {levels, {}}});
  const float at_600 = 6.0F * std::pow(1.0F / 12.0F, 1.106824F);
  check(std::abs(int(output[0]) - int(hdr_color::float_to_fp16(at_600))) <= 2, "HLG peak in fixed-gain subtraction");
}
void test_cycle_and_mapping() {
  const auto pq = AVCOL_TRC_SMPTE2084;
  const auto code = pq_sample(10.0F);
  const std::array<uint16_t, 6> left{{code, code, code, code, code, code}};
  const std::array<uint16_t, 6> right{{0, 0, 0, code, code, code}};
  std::array<uint16_t, 8> output{};
  std::array<uint16_t, 8> swapped{};
  auto mode = Mode::LegacyAbs;
  for (const auto expected : {Mode::AbsLinear, Mode::AbsSqrt, Mode::SignedDiverging, Mode::LegacyAbs}) {
    const auto next = difference_view::cycle(mode, true);
    check(next == expected && difference_view::cycle(next, false) == mode, "Y / Shift+Y order");
    mode = next;
  }
  for (const auto& mapping : std::array<std::pair<Mode, float>, 4>{{{Mode::LegacyAbs, 0.1F}, {Mode::AbsLinear, 0.25F}, {Mode::AbsSqrt, 0.5F}, {Mode::SignedDiverging, 0.75F}}}) {
    const float scale = mapping.first == Mode::LegacyAbs ? 100.0F : 40.0F;
    const hdr_difference::Settings settings{mapping.first, false, scale};
    hdr_difference::write_row(left.data(), right.data(), output.data(), 2, pq, pq, settings);
    hdr_difference::write_row(right.data(), left.data(), swapped.data(), 2, pq, pq, settings);
    check(std::abs(int(output[0]) - int(hdr_color::float_to_fp16(mapping.second))) <= 2, "expected HDR mapping");
    if (mapping.first == Mode::SignedDiverging) {
      check(output[4] == 0x3800 && swapped[4] == 0x3800, "signed identical pixels must be midpoint gray");
      check(std::abs(int(swapped[0]) - int(hdr_color::float_to_fp16(0.25F))) <= 2, "swapping should reverse the signed difference");
    } else {
      check(output == swapped && output[4] == 0, "absolute mapping is symmetric and equality is black");
    }
    check(output[3] == 0x3c00 && output[7] == 0x3c00, "difference output is opaque");
  }
}

void test_mixed_transfer() {
  const auto q = pq_sample(228.0F);
  const std::array<uint16_t, 3> pq{{q, q, q}}, hlg{{49151, 49151, 49151}};
  const auto pq_trc = AVCOL_TRC_SMPTE2084;
  const auto hlg_trc = AVCOL_TRC_ARIB_STD_B67;
  const hdr_difference::Settings settings{Mode::SignedDiverging, true, 100.0F};
  std::array<uint16_t, 4> forward{}, backward{};
  hdr_difference::write_row(pq.data(), hlg.data(), forward.data(), 1, pq_trc, hlg_trc, settings);
  hdr_difference::write_row(hlg.data(), pq.data(), backward.data(), 1, hlg_trc, pq_trc, settings);
  check(std::abs(int(forward[0]) - int(hdr_color::float_to_fp16(0.75F))) <= 8 &&
            std::abs(int(backward[0]) - int(hdr_color::float_to_fp16(0.25F))) <= 8,
        "mixed HDR subtraction resolves transfers and swap reverses its sign");
}

void test_sdr_against_pq() {
  const auto match = pq_sample(38.46F);
  const std::array<uint16_t, 3> sdr{{32768, 32768, 32768}}, pq{{match, match, match}};
  std::array<uint16_t, 4> result{};
  const auto check_at = [&](float white) {
    hdr_difference::write_row(sdr.data(), pq.data(), result.data(), 1, AVCOL_TRC_BT709, AVCOL_TRC_SMPTE2084,
                              {Mode::LegacyAbs, true, 100.0F, {white}});
    return result[0];
  };
  check(check_at(203.0F) < hdr_color::float_to_fp16(0.001F), "203-nit SDR midgray matches PQ 38.46 nits");
  const auto difference = hdr_color::float_to_fp16((38.46F - 18.95F) / 100.0F);
  check(std::abs(int(check_at(100.0F)) - int(difference)) <= 3, "100-nit SDR midgray differs by about 19.5 nits");
}

void test_sd_different_primaries() {
  const std::array<uint16_t, 3> red{{65535, 0, 0}};
  std::array<uint16_t, 4> out{};
  hdr_difference::write_row(red.data(), red.data(), out.data(), 1, AVCOL_TRC_SMPTE170M, AVCOL_TRC_SMPTE170M,
                            {Mode::LegacyAbs, false, 100.0F, {}, AVCOL_PRI_BT470BG, AVCOL_PRI_SMPTE170M});
  check(out[0] > hdr_color::float_to_fp16(.05F) && out[0] < hdr_color::float_to_fp16(.07F), "same SD code values in different gamuts must not be shortcut to black");
}

void test_adaptive_scale() {
  std::array<uint16_t, 300> left{};
  std::array<uint16_t, 300> right{};
  std::fill(left.begin(), left.end(), pq_sample(8.0F));
  std::fill(left.end() - 3, left.end(), pq_sample(900.0F));
  AVFrame l{}, r{};
  l.width = r.width = 100;
  l.height = r.height = 1;
  l.linesize[0] = r.linesize[0] = 600;
  l.data[0] = reinterpret_cast<uint8_t*>(left.data());
  r.data[0] = reinterpret_cast<uint8_t*>(right.data());
  const auto pq = AVCOL_TRC_SMPTE2084;
  check(std::fabs(hdr_difference::estimate_white_delta_nits(l, r, pq, pq, true) - 8.0F) < 0.1F, "P99 should ignore one bright outlier");
  check(hdr_difference::estimate_white_delta_nits(r, r, pq, pq, false) == 1.0F, "adaptive gain has a stable floor");
  left.fill(49151);
  l.color_trc = AVCOL_TRC_ARIB_STD_B67;
  r.color_trc = pq;
  const auto settings = hdr_difference::settings_for_frames(l, r, Mode::AbsLinear, true, {{100, hdr_color::HlgReference(600)}, {}});
  check(std::fabs(settings.white_delta_nits - 137.946F) < 0.01F, "HLG peak in adaptive subtraction");

  // Identical signal codes can represent different absolute light levels.
  const hdr_color::ReferencePair levels{{100, hdr_color::HlgReference(600)}, {203}};
  for (auto transfer : {AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_BT709}) {
    const bool hlg = transfer == AVCOL_TRC_ARIB_STD_B67;
    left.fill(hlg ? 49151 : 65535);
    l.color_trc = transfer;
    const auto diff = hdr_difference::settings_for_frames(l, l, Mode::AbsLinear, true, levels);
    check(std::fabs(diff.white_delta_nits - (hlg ? 65.201F : 103.0F)) < 0.02F, "different reference levels in adaptive scale");
    std::array<uint16_t, 4> out{};
    hdr_difference::write_row(left.data(), left.data(), out.data(), 1, transfer, transfer, diff);
    check(std::abs(hdr_color::scrgb_half_to_float(out[0]) - 1.0F) < 0.001F, "identical codes shortcut ignored the reference levels");
  }
}
}  // namespace

int main() {
  try {
    test_pq();
    test_hlg();
    test_cycle_and_mapping();
    test_adaptive_scale();
    test_mixed_transfer();
    test_sdr_against_pq();
    test_sd_different_primaries();
    std::puts("test_hdr_difference: OK");
    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}
