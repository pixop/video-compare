#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include "hdr_color.h"

namespace {

bool near(float a, float b, float eps) {
  return std::fabs(a - b) <= eps;
}

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

uint16_t pq_sample(float nits) {
  const float pq = hdr_color::linear_nits_to_pq_signal(nits);

  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, pq)) * 65535.0F));
}

uint16_t hlg_sample(float signal) {
  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, signal)) * 65535.0F));
}

int test_pq_203_neutral_luminance() {
  hdr_color::ensure_pq_rgb48_lut_initialized();

  const uint16_t s = pq_sample(203.0F);
  const hdr_color::HdrRgb48PixelPhotometry photo = hdr_color::hdr_rgb48_pixel_photometry(s, s, s, AVCOL_TRC_SMPTE2084);
  if (!photo.valid) {
    return fail("PQ photometry must be valid");
  }

  if (!near(photo.y_bt2020_nits, 203.0F, 6.0F)) {
    return fail("PQ ~203 nit neutral Yvideo");
  }

  return EXIT_SUCCESS;
}

int test_hlg_075_neutral_luminance() {
  const uint16_t s = hlg_sample(0.75F);
  const hdr_color::HdrRgb48PixelPhotometry photo = hdr_color::hdr_rgb48_pixel_photometry(s, s, s, AVCOL_TRC_ARIB_STD_B67);
  if (!photo.valid) {
    return fail("HLG photometry must be valid");
  }

  if (!near(photo.y_bt2020_nits, 203.0F, 6.0F)) {
    return fail("HLG 0.75 neutral Yvideo");
  }

  return EXIT_SUCCESS;
}

int test_display_transform_parity_pq() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  const float ref = hdr_color::kWindowsScrgbContentWhiteNits;
  const uint16_t s = pq_sample(203.0F);

  const auto scrgb = hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(s, s, s, AVCOL_TRC_SMPTE2084, ref);
  const float expected = 203.0F / ref;

  if (!near(scrgb[0], expected, 0.05F) || !near(scrgb[1], expected, 0.05F) || !near(scrgb[2], expected, 0.05F)) {
    return fail("PQ scRGB parity with display upload path");
  }

  return EXIT_SUCCESS;
}

int test_display_transform_parity_hlg() {
  const float ref = hdr_color::platform_scrgb_content_white_nits();
  const uint16_t s = hlg_sample(0.75F);

  const auto scrgb = hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(s, s, s, AVCOL_TRC_ARIB_STD_B67, ref);
  const float expected = hdr_color::hlg_signal_to_display_nits(0.75F) / ref;

  if (!near(scrgb[0], expected, 0.06F)) {
    return fail("HLG scRGB parity with display upload path");
  }

  return EXIT_SUCCESS;
}

int test_asymmetric_luminance_and_delta_sign() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  const hdr_color::HdrRgb48PixelPhotometry bright = hdr_color::hdr_rgb48_pixel_photometry(pq_sample(450.0F), pq_sample(100.0F), pq_sample(75.0F), AVCOL_TRC_SMPTE2084);
  const hdr_color::HdrRgb48PixelPhotometry dim = hdr_color::hdr_rgb48_pixel_photometry(pq_sample(80.0F), pq_sample(80.0F), pq_sample(80.0F), AVCOL_TRC_SMPTE2084);

  if (!bright.valid || !dim.valid) {
    return fail("asymmetric PQ valid");
  }

  if (bright.y_bt2020_nits <= dim.y_bt2020_nits) {
    return fail("brighter patch must have higher Yvideo");
  }

  const float delta_lr = bright.y_bt2020_nits - dim.y_bt2020_nits;
  const float delta_rl = dim.y_bt2020_nits - bright.y_bt2020_nits;

  if (!(delta_lr > 0.0F && delta_rl < 0.0F)) {
    return fail("signed dY(L-R) must flip when sides swap");
  }

  const float expected_y = hdr_color::bt2020_photometric_luminance_nits(450.0F, 100.0F, 75.0F);
  if (!near(bright.y_bt2020_nits, expected_y, 15.0F)) {
    return fail("asymmetric BT.2020 Y from linear nits");
  }

  return EXIT_SUCCESS;
}

int test_invalid_transfer_no_nits() {
  const uint16_t s = pq_sample(100.0F);
  const hdr_color::HdrRgb48PixelPhotometry photo = hdr_color::hdr_rgb48_pixel_photometry(s, s, s, AVCOL_TRC_UNSPECIFIED);

  if (photo.valid || photo.y_bt2020_nits > 0.0F) {
    return fail("invalid transfer must not report photometry");
  }

  return EXIT_SUCCESS;
}

int test_sdr_pq_regression() {
  if (hdr_color::pq_signal_to_linear_nits(0.0F) != 0.0F) {
    return fail("PQ zero regression");
  }

  return EXIT_SUCCESS;
}

}  // namespace

int main() {
  const struct {
    const char* name;
    int (*fn)();
  } cases[] = {
      {"pq_203_neutral", test_pq_203_neutral_luminance},
      {"hlg_075_neutral", test_hlg_075_neutral_luminance},
      {"parity_pq", test_display_transform_parity_pq},
      {"parity_hlg", test_display_transform_parity_hlg},
      {"asymmetric_delta", test_asymmetric_luminance_and_delta_sign},
      {"invalid_transfer", test_invalid_transfer_no_nits},
      {"sdr_regression", test_sdr_pq_regression},
  };

  for (const auto& c : cases) {
    if (c.fn() != EXIT_SUCCESS) {
      std::cerr << "in " << c.name << "\n";
      return EXIT_FAILURE;
    }
  }

  std::cout << "test_hdr_pixel_readout: OK\n";
  std::cout << "  tolerances: PQ/HLG neutral Yvideo +/-6 nits; asymmetric Y +/-15 nits; scRGB parity +/-0.05-0.06\n";
  std::cout << "  interactive HDR pixel picker on macOS/Windows remains hardware-unverified\n";

  return EXIT_SUCCESS;
}