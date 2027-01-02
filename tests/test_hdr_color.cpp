#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#include "hdr_color.h"

namespace {

bool near(float a, float b, float eps) {
  return std::fabs(a - b) <= eps;
}

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

int test_input_gain() {
  using namespace hdr_color;

  const AVColorTransferCharacteristic transfers[] = {
      AVCOL_TRC_SMPTE2084,
      AVCOL_TRC_ARIB_STD_B67,
      AVCOL_TRC_BT709,
      AVCOL_TRC_SMPTE170M,
      AVCOL_TRC_GAMMA22,
      AVCOL_TRC_GAMMA28,
      AVCOL_TRC_IEC61966_2_1,
      AVCOL_TRC_BT2020_10,
      AVCOL_TRC_BT2020_12,
      AVCOL_TRC_LINEAR,
  };

  for (const auto trc : transfers) {
    for (const float gain : {0.5F, 1.0F, 2.03F}) {
      const auto table = make_rgb48_gain_lut(trc, gain);
      if (table->front() != 0 || (gain > 1.0F && table->back() != 65535) || !std::is_sorted(table->begin(), table->end())) {
        return fail("Input gain must preserve black, clip highlights and remain monotone");
      }

      for (size_t i = 0; i < table->size(); ++i) {
        if ((gain <= 1.0F && (*table)[i] > i) || (gain >= 1.0F && (*table)[i] < i)) {
          return fail("Input gain moved a code in the wrong direction");
        }
      }

      // Check the final display light, including the shared HLG OOTF on non-neutral pixels.
      const auto sdr_primaries = trc == AVCOL_TRC_SMPTE170M ? AVCOL_PRI_SMPTE170M : AVCOL_PRI_BT709;
      const bool bt2020 = trc == AVCOL_TRC_BT2020_10 || trc == AVCOL_TRC_BT2020_12;
      const auto primaries = is_sdr_comparison_transfer(trc) && !bt2020 ? sdr_primaries : AVCOL_PRI_BT2020;

      const auto decode = [&](uint16_t r, uint16_t g, uint16_t b) { return hdr_rgb48_pixel_to_display_linear_nits(r, g, b, trc, {203.0F}, primaries); };

      // Leave headroom for 2.03x even with a linear transfer.
      const uint16_t red = trc == AVCOL_TRC_LINEAR ? 32000 : 42500;
      const auto before = decode(red, 30000, 16000);
      const auto after = decode((*table)[red], (*table)[30000], (*table)[16000]);

      for (size_t c = 0; c < before.size(); ++c) {
        const float expected = before[c] * gain;
        if (!near(after[c], expected, expected * 0.0003F)) {
          return fail("Incorrect linear light gain for transfer " + std::to_string(trc));
        }
      }
    }
  }

  const auto pq = make_rgb48_gain_lut(AVCOL_TRC_SMPTE2084, 2.03F);
  if (!near(pq_rgb48_full_range_sample_to_nits((*pq)[33297]), 203.0F, 0.1F)) {
    return fail("PQ 100 nits at 2.03x must reach 203 nits");
  }

  const auto srgb = make_rgb48_gain_lut(AVCOL_TRC_IEC61966_2_1, 2.0F);
  if ((*srgb)[1000] != 2000) {
    return fail("sRGB input gain in the linear toe");
  }

  return EXIT_SUCCESS;
}

int test_sdr_color() {
  using namespace hdr_color;

  // Independent reference values for RGB48 (32768, 12000, 3000), using
  // D65 RGB -> XYZ -> BT.2020 with the H.273 primary chromaticities.
  const struct {
    AVColorTransferCharacteristic transfer;
    AVColorPrimaries primaries;
    std::array<float, 3> nits;
  } probes[] = {
      {AVCOL_TRC_BT2020_10, AVCOL_PRI_BT2020, {18.947151F, 1.700196F, 0.061032F}},
      {AVCOL_TRC_BT2020_12, AVCOL_PRI_BT2020, {18.947151F, 1.700196F, 0.061032F}},
      {AVCOL_TRC_BT709, AVCOL_PRI_BT2020, {18.947151F, 1.700196F, 0.061032F}},
      {AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709, {14.446216F, 3.700626F, 0.668173F}},
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_SMPTE432, {16.710360F, 3.628439F, 0.374345F}},
      {AVCOL_TRC_LINEAR, AVCOL_PRI_SMPTE432, {41.546468F, 19.589071F, 4.764456F}},
  };

  for (const auto& probe : probes) {
    if (!is_sdr_comparison_transfer(probe.transfer) || std::string(native_hdr_transfer_label(probe.transfer)) == "?") {
      return fail("missing SDR transfer or scope label " + std::to_string(probe.transfer));
    }

    for (const float white : {100.0F, 203.0F}) {
      const auto nits = hdr_rgb48_pixel_to_display_linear_nits(32768, 12000, 3000, probe.transfer, {white}, probe.primaries);

      for (size_t i = 0; i < 3; ++i) {
        if (!near(nits[i], probe.nits[i] * white / 100, 0.0002F)) {
          return fail("wrong SDR linear RGB for transfer " + std::to_string(probe.transfer) + ", primaries " + std::to_string(probe.primaries));
        }
      }
    }
  }

  for (const auto trc : {AVCOL_TRC_BT2020_10, AVCOL_TRC_BT2020_12}) {
    if (sdr_linearization_lut(trc) != sdr_linearization_lut(AVCOL_TRC_BT709)) {
      return fail("BT.2020 SDR should share BT.1886 linearization");
    }
  }

  const auto* linear = sdr_linearization_lut(AVCOL_TRC_LINEAR);
  const auto* gamma22 = sdr_linearization_lut(AVCOL_TRC_GAMMA22);

  for (int i = 0; i <= 65535; ++i) {
    const double v = i / 65535.0;

    if (!near(linear[i], v, 1e-7F) || !near(gamma22[i], std::pow(v, 2.2), 3e-7F)) {
      return fail("linear or gamma 2.2 ramp at code " + std::to_string(i));
    }
  }

  // P3 red lies slightly outside BT.2020. Keep signed channels until output.
  const auto p3 = hdr_rgb48_full_range_pixel_to_scrgb_linear(65535, 0, 0, AVCOL_TRC_IEC61966_2_1, 100, {}, AVCOL_PRI_SMPTE432);
  const auto wide = hdr_rgb48_full_range_pixel_to_scrgb_linear(65535, 0, 0, AVCOL_TRC_BT709, 100, {}, AVCOL_PRI_BT2020);

  if (!near(p3[0], 1.224940F, 0.00001F) || !near(p3[1], -0.042057F, 0.00001F) || !near(p3[2], -0.019638F, 0.00001F)) {
    return fail("P3 red must reach signed scRGB");
  }

  if (!near(wide[0], 1.660496F, 0.00001F) || !near(wide[1], -0.124547F, 0.00001F) || !near(wide[2], -0.018154F, 0.00001F)) {
    return fail("BT.2020 SDR red must reach signed scRGB");
  }

  return EXIT_SUCCESS;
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

    if (!near(pq_rgb48_full_range_sample_to_nits(pq[0]), 400.0F, 1.0F) || pq_rgb48_full_range_sample_to_nits(pq[1]) > 0.1F || pq_rgb48_full_range_sample_to_nits(pq[2]) > 0.1F) {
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
  using namespace hdr_color;

  if (hlg_rgb48_full_range_sample_to_relative_linear(65535) != 1.0F) {
    return fail("The last HLG LUT entry must be exact reference white");
  }

  // BT.2100-3 Table 5, Note 5f. Values include RGB48 rounding of 75% to 49151.
  const struct {
    float peak, gamma, gray, red_y;
  } cases[] = {
      {1, 0.420344F, 0.57218F, 0.32622F},
      {100, 0.845907F, 32.513F, 10.495F},
      {399, 1.043723F, 99.754F, 24.718F},
      {400, 1.032865F, 101.456F, 25.507F},
      {600, 1.106824F, 137.946F, 31.416F},
      {1000, 1.2F, 203.147F, 40.847F},
      {2000, 1.326433F, 343.488F, 58.326F},
      {2001, 1.333301F, 340.539F, 57.297F},
      {4000, 1.481185F, 559.341F, 77.231F},
      {10000, 1.702316F, 1042.470F, 107.103F},
  };

  for (const auto& c : cases) {
    const HlgReference hlg(c.peak);
    const auto red = hdr_rgb48_pixel_photometry(49151, 0, 0, AVCOL_TRC_ARIB_STD_B67, {203, hlg});

    if (!near(hlg.system_gamma(), c.gamma, 1e-6F) || !near(hlg_signal_to_display_nits(0.75F, hlg), c.gray, 0.003F) || !near(red.y_bt2020_nits, c.red_y, 0.003F) || !near(hlg_signal_to_display_nits(1, hlg), c.peak, c.peak * 1e-6F) ||
        float_to_fp16(hlg_signal_to_display_nits(0, hlg)) != 0) {
      return fail("HLG system gamma or display light at " + std::to_string(c.peak) + " nits");
    }

    // Test a non-neutral pixel low enough to avoid clipping even at the lowest gamma.
    const auto table = make_rgb48_gain_lut(AVCOL_TRC_ARIB_STD_B67, 2, hlg);

    const auto before = hlg_rgb48_pixel_to_display_linear_nits(30000, 20000, 10000, hlg);
    const auto after = hlg_rgb48_pixel_to_display_linear_nits((*table)[30000], (*table)[20000], (*table)[10000], hlg);

    for (size_t i = 0; i < before.size(); ++i) {
      if (!near(after[i] / before[i], 2, 0.0005F)) {
        return fail("HLG input gain must follow system gamma");
      }
    }
  }

  if (hlg_signal_to_display_nits(0.75F) != hlg_signal_to_display_nits(0.75F, HlgReference(1000))) {
    return fail("HLG default reference peak");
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

// Decode finite binary16 without relying on compiler support for a half type.
float half_value(const uint16_t bits) {
  const int exponent = (bits >> 10) & 31;
  const int mantissa = (bits & 1023) + (exponent ? 1024 : 0);

  const float magnitude = std::ldexp(static_cast<float>(mantissa), exponent ? exponent - 25 : -24);

  return bits & 0x8000U ? -magnitude : magnitude;
}

int test_half_truncation() {
  using hdr_color::float_to_fp16;

  for (unsigned bits = 0; bits < 0x7c00; ++bits) {
    const float exact = half_value(bits);
    const float upper = std::nextafter(half_value(bits + 1), 0.0F);

    for (float value : {exact, upper}) {
      if (float_to_fp16(value) != bits || float_to_fp16(-value) != (bits | 0x8000U)) {
        return fail("signed binary16 truncation at " + std::to_string(bits));
      }
    }
  }

  // Clang -ffast-math can discard a literal NaN at the call site. Load
  // binary32 payloads at runtime to exercise the actual conversion.
  const volatile uint32_t inputs[] = {0x47800000U, 0xc7800000U, 0x7f800000U, 0xff800000U, 0x7fc00000U, 0xffc00001U};
  const uint16_t expected[] = {0x7c00U, 0xfc00U, 0x7c00U, 0xfc00U, 0x7e00U, 0x7e00U};

  for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
    const uint32_t bits = inputs[i];
    float value;
    std::memcpy(&value, &bits, sizeof(value));

    if (float_to_fp16(value) != expected[i]) {
      return fail("binary16 overflow, infinity or NaN");
    }
  }

  return EXIT_SUCCESS;
}

int test_optimized_hdr_upload() {
  using namespace hdr_color;

  if (select_hdr_upload_row(AVCOL_TRC_BT709) || select_hdr_upload_row(AVCOL_TRC_IEC61966_2_1) || select_hdr_upload_row(AVCOL_TRC_SMPTE170M) || select_hdr_upload_row(AVCOL_TRC_GAMMA28) || select_hdr_upload_row(AVCOL_TRC_UNSPECIFIED)) {
    return fail("non-HDR transfer must keep the original scalar upload path");
  }

  std::vector<uint16_t> input;

  const auto add = [&](uint16_t r, uint16_t g, uint16_t b) { input.insert(input.end(), {r, g, b}); };

  // Exercise all neutral codes, including black, HLG's breakpoint, and 10,000-nit PQ.
  for (unsigned code = 0; code < 65536U; ++code) {
    add(code, code, code);
  }

  // Strongly saturated values exercise signed scRGB and colors beyond unity.
  for (const uint16_t r : {0, 1, 200, 4096, 32767, 32768, 32769, 48000, 65535}) {
    for (const uint16_t g : {0, 512, 32768, 50000, 65535}) {
      for (const uint16_t b : {0, 1000, 32768, 53000, 65535}) {
        add(r, g, b);
      }
    }
  }

  uint32_t state = 0x15c02d5U;

  for (unsigned i = 0; i < 65536U * 3U; ++i) {
    state = state * 1664525U + 1013904223U;
    input.push_back(static_cast<uint16_t>(state >> 16));
  }

  const struct {
    AVColorTransferCharacteristic transfer;
    HlgReference hlg;
  } cases[] = {
      {AVCOL_TRC_SMPTE2084, {}},
      {AVCOL_TRC_ARIB_STD_B67, {}},
      {AVCOL_TRC_ARIB_STD_B67, HlgReference(100)},
      {AVCOL_TRC_ARIB_STD_B67, HlgReference(600)},
      {AVCOL_TRC_ARIB_STD_B67, HlgReference(4000)},
  };

  for (const float white : {kWindowsScrgbContentWhiteNits, kMacOsNominalEdrWhiteNits}) {
    for (const auto& c : cases) {
      const auto transfer = c.transfer;
      const auto convert = select_hdr_upload_row(transfer);
      if (!convert) {
        return fail("missing HDR upload converter");
      }

      size_t pixel = 0;
      bool had_negative = false, had_highlight = false;
      unsigned row = 0;

      const int widths[] = {0, 1, 7, 127, 128, 129, 263, 1920, 3840};
      constexpr uint16_t sentinel = 0xdeadU;

      while (pixel < input.size() / 3) {
        const int width = std::min(static_cast<int>(input.size() / 3 - pixel), widths[row++ % 9]);
        std::vector<uint16_t> output(4 * width + 8, sentinel);

        convert(input.data() + 3 * pixel, output.data() + 4, width, white, c.hlg);

        for (int i = 0; i < 4; ++i) {
          if (output[i] != sentinel || output[4 * width + 4 + i] != sentinel) {
            return fail("HDR upload touched pixels outside the row region");
          }
        }

        for (int i = 0; i < width; ++i, ++pixel) {
          const auto* rgb = input.data() + 3 * pixel;
          const auto want = hdr_rgb48_full_range_pixel_to_scrgb_linear(rgb[0], rgb[1], rgb[2], transfer, white, {kDefaultSdrWhiteNits, c.hlg});
          const auto* actual = output.data() + 4 + 4 * i;

          // Moving the split by one column must reproduce the exact FP16 texel from a full redraw.
          uint16_t strip[4];
          convert(rgb, strip, 1, white, c.hlg);

          if (!std::equal(strip, strip + 4, actual)) {
            return fail("HDR upload depends on strip width: transfer " + std::to_string(transfer) + ", white " + std::to_string(white) + ", pixel " + std::to_string(pixel));
          }

          if (actual[3] != 0x3c00U) {
            return fail("HDR upload alpha must be exactly one");
          }

          for (int k = 0; k < 3; ++k) {
            const uint16_t reference = float_to_fp16(want[k]);
            const float ref = half_value(reference), got = half_value(actual[k]);

            // Compare channel error in nit-equivalent units. At bright levels an adjacent
            // binary16 bin alone can span multiple nits; below that, allow up to 0.01 nit.
            const uint16_t magnitude = reference & 0x7fffU;
            const float one_step_nits = (half_value(magnitude + 1U) - half_value(magnitude)) * white;
            const float error_nits = std::fabs(got - ref) * white;

            if ((actual[k] & 0x7c00U) == 0x7c00U || error_nits > std::max(0.01F, one_step_nits) || ((actual[k] ^ reference) & 0x8000U && ref != 0.0F && got != 0.0F)) {
              return fail("HDR upload exceeded channel error bound: transfer " + std::to_string(transfer) + ", white " + std::to_string(white) + ", pixel " + std::to_string(pixel) + ", error " + std::to_string(error_nits) + " nits");
            }

            had_negative |= got < 0.0F;
            had_highlight |= got > 1.0F;
          }
        }
      }

      if (!had_negative || !had_highlight) {
        return fail("HDR upload must preserve negative gamut components and highlights");
      }
    }
  }

  return EXIT_SUCCESS;
}

int test_sdr_upload_lut() {
  using namespace hdr_color;

  SdrUploadLut cache;

  for (const auto primaries : {AVCOL_PRI_SMPTE170M, AVCOL_PRI_BT470BG, AVCOL_PRI_BT2020, AVCOL_PRI_SMPTE432}) {
    if (cache.select(AVCOL_TRC_BT709, primaries, 80.0F, 100.0F)) {
      return fail("non-BT.709 primaries must keep the matrix conversion");
    }
  }

  for (const auto transfer : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_UNSPECIFIED}) {
    if (cache.select(transfer, AVCOL_PRI_BT709, 80.0F, 100.0F)) {
      return fail("non-SDR transfers must keep their existing upload path");
    }
  }

  // Test all input codes in each of the three positions, without giving the channels
  // identical values; an RGB-order error would be invisible in a neutral ramp.
  constexpr int width = 65536;
  std::vector<uint16_t> input(3 * width), output(4 * width + 8, 0xdeadU);

  for (int i = 0; i < width; ++i) {
    input[3 * i] = static_cast<uint16_t>(i);
    input[3 * i + 1] = static_cast<uint16_t>(width - 1 - i);
    input[3 * i + 2] = static_cast<uint16_t>(i ^ 0x936b);
  }

  // Alternate scales and revisit the initial values to catch stale cached tables.
  for (const auto& reference : {
           std::array<float, 2>{80.0F, 100.0F},
           {100.0F, 203.0F},
           {100.0F, 100.0F},
           {80.0F, 203.0F},
           {80.0F, 100.0F},
           {100.0F, 123.45F},
       }) {
    const float white = reference[0], sdr_white = reference[1];
    const auto* shared = cache.select(AVCOL_TRC_BT709, AVCOL_PRI_BT709, white, sdr_white);

    if (!shared || shared != cache.select(AVCOL_TRC_SMPTE170M, AVCOL_PRI_BT709, white, sdr_white)) {
      return fail("BT.709 and SMPTE170M must reuse the shared BT.1886 table");
    }

    for (const auto transfer : {AVCOL_TRC_BT709, AVCOL_TRC_IEC61966_2_1, AVCOL_TRC_GAMMA28, AVCOL_TRC_SMPTE170M, AVCOL_TRC_GAMMA22, AVCOL_TRC_LINEAR}) {
      const auto* table = cache.select(transfer, AVCOL_PRI_BT709, white, sdr_white);
      if (!table || table != cache.select(transfer, AVCOL_PRI_BT709, white, sdr_white)) {
        return fail("SDR upload table must be present and cached");
      }

      SdrUploadLut::convert_row(input.data(), output.data() + 4, width, *table);

      for (int i = 0; i < 4; ++i) {
        if (output[i] != 0xdeadU || output[4 * width + 4 + i] != 0xdeadU) {
          return fail("SDR upload wrote outside the row");
        }
      }

      for (int i = 0; i < width; ++i) {
        const auto* rgb = input.data() + 3 * i;
        const auto expected = hdr_rgb48_full_range_pixel_to_scrgb_linear(rgb[0], rgb[1], rgb[2], transfer, white, {sdr_white}, AVCOL_PRI_BT709);
        const auto* actual = output.data() + 4 * (i + 1);

        if (actual[0] != float_to_fp16(expected[0]) || actual[1] != float_to_fp16(expected[1]) || actual[2] != float_to_fp16(expected[2]) || actual[3] != 0x3c00U) {
          return fail("SDR upload lost bit parity at RGB48 code " + std::to_string(i) + ", transfer " + std::to_string(transfer));
        }
      }
    }
  }

  return EXIT_SUCCESS;
}

}  // namespace

int main() {
  const struct {
    const char* name;
    int (*fn)();
  } cases[] = {
      {"sdr_color", test_sdr_color},
      {"input_gain", test_input_gain},
      {"pq_reference", test_pq_reference_luminance},
      {"half_truncation", test_half_truncation},
      {"optimized_hdr_upload", test_optimized_hdr_upload},
      {"sdr_upload_lut", test_sdr_upload_lut},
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
