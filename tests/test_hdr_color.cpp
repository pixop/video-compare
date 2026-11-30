#include "hdr_color.h"
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>

namespace {

bool near(float a, float b, float eps) {
  return std::fabs(a - b) <= eps;
}

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

int test_pq_reference_luminance() {
  const float pq_100nits = 0.508078421517399F;
  const float nits = hdr_color::pq_signal_to_linear_nits(pq_100nits);
  if (!near(nits, 100.0F, 0.5F)) {
    return fail("PQ reference luminance");
  }
  return EXIT_SUCCESS;
}

int test_scrgb_neutral_nits(float nits, float reference_nits) {
  const float pq = hdr_color::linear_nits_to_pq_signal(nits);
  const float pq_clamped = std::min(1.0F, std::max(0.0F, pq));
  const uint16_t sample = static_cast<uint16_t>(std::lround(pq_clamped * 65535.0F));
  const auto scrgb = hdr_color::pq_rgb48_full_range_pixel_to_scrgb_linear(sample, sample, sample, reference_nits);
  const float expected = nits / reference_nits;
  if (!near(scrgb[0], expected, 0.03F) || !near(scrgb[1], expected, 0.03F) || !near(scrgb[2], expected, 0.03F)) {
    return fail("scRGB neutral at " + std::to_string(nits) + " nits");
  }
  return EXIT_SUCCESS;
}

int test_scrgb_neutrals_windows() {
  const float ref = hdr_color::kWindowsScrgbContentWhiteNits;
  for (const float nits : {80.0F, 100.0F, 203.0F, 1000.0F}) {
    if (test_scrgb_neutral_nits(nits, ref) != EXIT_SUCCESS) {
      return EXIT_FAILURE;
    }
  }
  return EXIT_SUCCESS;
}

int test_sdl_level_not_used_as_nits() {
  const float ref = hdr_color::platform_scrgb_content_white_nits();
  const float pq = hdr_color::linear_nits_to_pq_signal(100.0F);
  const uint16_t sample = static_cast<uint16_t>(std::lround(pq * 65535.0F));
  const auto correct = hdr_color::pq_rgb48_full_range_pixel_to_scrgb_linear(sample, sample, sample, ref);
  const auto wrong = hdr_color::pq_rgb48_full_range_pixel_to_scrgb_linear(sample, sample, sample, 1.0F);
  if (near(correct[0], wrong[0], 0.1F)) {
    return fail("using SDL normalized level (1.0) as nits must not match platform reference");
  }
  return EXIT_SUCCESS;
}

int test_above_one_scrgb() {
  const float ref = hdr_color::platform_scrgb_content_white_nits();
  const uint16_t hot = 52000;
  const auto scrgb = hdr_color::pq_rgb48_full_range_pixel_to_scrgb_linear(hot, hot, hot, ref);
  if (scrgb[0] <= 1.0F) {
    return fail("expected scRGB > 1.0 for bright PQ");
  }
  return EXIT_SUCCESS;
}

int test_wide_gamut_negative_channel() {
  const float ref = hdr_color::platform_scrgb_content_white_nits();
  const uint16_t full = 60000;
  const auto scrgb = hdr_color::pq_rgb48_full_range_pixel_to_scrgb_linear(full, 8192, 8192, ref);
  if (scrgb[1] >= 0.0F || scrgb[2] >= 0.0F) {
    return fail("expected negative scRGB channels outside 709 gamut");
  }
  return EXIT_SUCCESS;
}

int test_hdr_screenshot_pq() {
  using namespace hdr_color;
  for (const float ref : {kWindowsScrgbContentWhiteNits, kMacOsNominalEdrWhiteNits}) {
    for (const float relative : {0.0F, 1.0F, 1000.0F / ref}) {
      const uint16_t half = float_to_fp16(relative);
      const auto pq = scrgb_fp16_to_pq_rgb48(half, half, half, ref);
      for (const auto sample : pq) {
        if (!near(pq_rgb48_full_range_sample_to_nits(sample), relative * ref, 1.0F)) {
          return fail("HDR screenshot must preserve black, reference white, and 1,000-nit highlights");
        }
      }
    }

    // Wide-gamut red encodes as scRGB with negative green and blue. Clipping
    // before the inverse matrix would tint or desaturate the screenshot.
    const auto red = mat3_mul(kBt2020ToBt709Matrix, {400.0F / ref, 0.0F, 0.0F});
    const auto pq = scrgb_fp16_to_pq_rgb48(float_to_fp16(red[0]), float_to_fp16(red[1]), float_to_fp16(red[2]), ref);
    if (!near(pq_rgb48_full_range_sample_to_nits(pq[0]), 400.0F, 1.0F) ||
        pq_rgb48_full_range_sample_to_nits(pq[1]) > 0.1F || pq_rgb48_full_range_sample_to_nits(pq[2]) > 0.1F) {
      return fail("HDR screenshot must preserve wide-gamut color");
    }
  }
  const auto invalid = scrgb_fp16_to_pq_rgb48(0x7c00U, 0x7e00U, 0xfc00U, 100.0F);
  if (invalid != std::array<uint16_t, 3>{0, 0, 0}) {
    return fail("HDR screenshot non-finite channels");
  }
  return EXIT_SUCCESS;
}

int test_lut_matches_direct() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  for (uint16_t s : {0U, 1000U, 32768U, 60000U, 65535U}) {
    const float direct = hdr_color::pq_signal_to_linear_nits(static_cast<float>(s) / 65535.0F);
    const float lut = hdr_color::pq_rgb48_full_range_sample_to_nits(s);
    if (!near(direct, lut, 0.05F)) {
      return fail("PQ LUT mismatch");
    }
  }
  return EXIT_SUCCESS;
}

int test_sdr_regression_unchanged() {
  if (hdr_color::pq_signal_to_linear_nits(0.0F) != 0.0F) {
    return fail("PQ zero");
  }
  return EXIT_SUCCESS;
}

int test_hlg_ootf_reference_display() {
  const float nits = hdr_color::hlg_signal_to_display_nits(0.75F);
  if (!near(nits, 203.0F, 4.0F)) {
    return fail("HLG 0.75 signal OOTF display nits");
  }
  return EXIT_SUCCESS;
}

int test_hlg_rgb48_scrgb_neutral() {
  const float ref = hdr_color::platform_scrgb_content_white_nits();
  const uint16_t sample = static_cast<uint16_t>(std::lround(0.75F * 65535.0F));
  const auto scrgb = hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(sample, sample, sample, AVCOL_TRC_ARIB_STD_B67, ref);
  const float expected = hdr_color::hlg_signal_to_display_nits(0.75F) / ref;
  if (!near(scrgb[0], expected, 0.06F)) {
    return fail("HLG neutral scRGB");
  }
  return EXIT_SUCCESS;
}

uint16_t hlg_sig(const float s) {
  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, s)) * 65535.0F));
}

int test_hlg_saturated_red_y_scene() {
  const uint16_t r = hlg_sig(0.75F);
  const uint16_t z = hlg_sig(0.0F);
  const auto photo = hdr_color::hdr_rgb48_pixel_photometry(r, z, z, AVCOL_TRC_ARIB_STD_B67);
  if (!near(photo.y_bt2020_nits, 40.85F, 1.5F)) {
    return fail("HLG (0.75,0,0) Y_scene must be ~40.85 nits not per-channel OOTF");
  }
  if (near(photo.y_bt2020_nits, 53.37F, 1.0F)) {
    return fail("HLG saturated Y must not match wrong per-channel gamma");
  }
  return EXIT_SUCCESS;
}

int test_hlg_colored_preserves_rgb_ratios() {
  const uint16_t r = hlg_sig(0.75F);
  const uint16_t g = hlg_sig(0.50F);
  const uint16_t b = hlg_sig(0.25F);
  const auto nits = hdr_color::hlg_rgb48_pixel_to_display_linear_nits(r, g, b);
  const float rs = hdr_color::hlg_signal_to_relative_linear(0.75F);
  const float gs = hdr_color::hlg_signal_to_relative_linear(0.50F);
  const float bs = hdr_color::hlg_signal_to_relative_linear(0.25F);
  if (gs < 1e-4F || bs < 1e-4F) {
    return fail("HLG test setup");
  }
  const float rg = nits[0] / nits[1];
  const float rb = nits[0] / nits[2];
  if (!near(rg, rs / gs, 0.02F) || !near(rb, rs / bs, 0.02F)) {
    return fail("HLG display nits must preserve scene-linear RGB ratios");
  }
  return EXIT_SUCCESS;
}

int test_hlg_black() {
  const auto photo = hdr_color::hdr_rgb48_pixel_photometry(0U, 0U, 0U, AVCOL_TRC_ARIB_STD_B67);
  if (photo.y_bt2020_nits > 0.01F || photo.r_nits > 0.01F) {
    return fail("HLG black");
  }
  return EXIT_SUCCESS;
}

int test_pq_unchanged_after_hlg_refactor() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  const uint16_t s = static_cast<uint16_t>(std::lround(hdr_color::linear_nits_to_pq_signal(100.0F) * 65535.0F));
  const auto photo = hdr_color::hdr_rgb48_pixel_photometry(s, s, s, AVCOL_TRC_SMPTE2084);
  if (!near(photo.y_bt2020_nits, 100.0F, 0.5F)) {
    return fail("PQ photometry unchanged");
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main() {
  const struct {
    const char* name;
    int (*fn)();
  } cases[] = {
      {"pq_reference", test_pq_reference_luminance},
      {"scrgb_neutrals", test_scrgb_neutrals_windows},
      {"sdl_level_guard", test_sdl_level_not_used_as_nits},
      {"above_one", test_above_one_scrgb},
      {"wide_gamut", test_wide_gamut_negative_channel},
      {"screenshot_pq", test_hdr_screenshot_pq},
      {"lut", test_lut_matches_direct},
      {"sdr_regression", test_sdr_regression_unchanged},
      {"hlg_ootf", test_hlg_ootf_reference_display},
      {"hlg_scrgb_neutral", test_hlg_rgb48_scrgb_neutral},
      {"hlg_saturated_y", test_hlg_saturated_red_y_scene},
      {"hlg_rgb_ratios", test_hlg_colored_preserves_rgb_ratios},
      {"hlg_black", test_hlg_black},
      {"pq_unchanged", test_pq_unchanged_after_hlg_refactor},
  };
  for (const auto& c : cases) {
    if (c.fn() != EXIT_SUCCESS) {
      std::cerr << "in " << c.name << "\n";
      return EXIT_FAILURE;
    }
  }
  std::cout << "test_hdr_color: OK\n";
  return EXIT_SUCCESS;
}