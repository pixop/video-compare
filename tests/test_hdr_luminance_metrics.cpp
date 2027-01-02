#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
#include "conversion_geometry.h"
#include "hdr_color.h"
#include "hdr_luminance_metrics.h"
extern "C" {
#include <libavutil/imgutils.h>
}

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

struct FrameHolder {
  AVFrame* frame{nullptr};

  explicit FrameHolder(const int w, const int h, const AVColorTransferCharacteristic trc) {
    frame = av_frame_alloc();
    frame->width = w;
    frame->height = h;
    frame->format = AV_PIX_FMT_RGB48LE;
    frame->color_trc = trc;
    frame->color_range = AVCOL_RANGE_JPEG;

    av_frame_get_buffer(frame, 32);
  }

  ~FrameHolder() { av_frame_free(&frame); }

  void fill_neutral_pq(const float nits) { fill_neutral(pq_sample(nits)); }

  void fill_neutral(const uint16_t s) {
    for (int y = 0; y < frame->height; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);

      for (int x = 0; x < frame->width; ++x) {
        row[x * 3 + 0] = s;
        row[x * 3 + 1] = s;
        row[x * 3 + 2] = s;
      }
    }
  }

  void fill_colored_pq(const float r, const float g, const float b) {
    for (int y = 0; y < frame->height; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);

      for (int x = 0; x < frame->width; ++x) {
        row[x * 3 + 0] = pq_sample(r);
        row[x * 3 + 1] = pq_sample(g);
        row[x * 3 + 2] = pq_sample(b);
      }
    }
  }
};

int test_identical_pairs() {
  FrameHolder left(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder right(32, 32, AVCOL_TRC_SMPTE2084);

  left.fill_neutral_pq(203.0F);
  right.fill_neutral_pq(203.0F);

  const auto m = hdr_luminance_metrics::compare_rgb48_crops(*left.frame, *right.frame, 32, 32);
  if (!m.ok || m.psnr != "inf") {
    return fail("identical PQ luminance PSNR must be inf");
  }

  if (m.ssim == "n/a") {
    return fail("32x32 must support SSIM");
  }

  if (std::atof(m.ssim.c_str()) < 0.999F) {
    return fail("identical PQ luminance SSIM must be ~1");
  }

  return EXIT_SUCCESS;
}

int test_known_distortion() {
  FrameHolder left(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder right(32, 32, AVCOL_TRC_SMPTE2084);

  left.fill_neutral_pq(200.0F);
  right.fill_neutral_pq(220.0F);

  const auto m = hdr_luminance_metrics::compare_rgb48_crops(*left.frame, *right.frame, 32, 32);
  if (!m.ok || m.psnr == "inf" || m.psnr == "n/a") {
    return fail("distorted PQ luminance PSNR must be finite");
  }

  return EXIT_SUCCESS;
}

int test_symmetry() {
  FrameHolder left(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder right(32, 32, AVCOL_TRC_SMPTE2084);

  left.fill_colored_pq(450.0F, 120.0F, 80.0F);
  right.fill_colored_pq(100.0F, 100.0F, 100.0F);

  const auto lr = hdr_luminance_metrics::compare_rgb48_crops(*left.frame, *right.frame, 32, 32);
  const auto rl = hdr_luminance_metrics::compare_rgb48_crops(*right.frame, *left.frame, 32, 32);

  if (!lr.ok || !rl.ok || lr.psnr != rl.psnr || lr.ssim != rl.ssim) {
    return fail("PQ luminance metrics must be symmetric");
  }

  return EXIT_SUCCESS;
}

int test_colored_luminance_domain() {
  hdr_color::ensure_pq_rgb48_lut_initialized();

  const uint16_t rr = pq_sample(450.0F);
  const uint16_t gg = pq_sample(100.0F);
  const uint16_t bb = pq_sample(80.0F);

  const float pq_y = hdr_luminance_metrics::pq_encoded_luminance_from_rgb48(rr, gg, bb, AVCOL_TRC_SMPTE2084);
  const float photo_y = hdr_color::hdr_rgb48_pixel_photometry(rr, gg, bb, AVCOL_TRC_SMPTE2084).y_bt2020_nits;

  const float expected = hdr_color::linear_nits_to_pq_signal(photo_y);
  if (!near(pq_y, expected, 0.002F)) {
    return fail("colored patch PQ luminance domain");
  }

  return EXIT_SUCCESS;
}

int test_pq_hlg_equivalent_neutral_metric_domain() {
  const uint16_t pq_s = pq_sample(203.0F);
  const uint16_t hlg_s = hlg_sample(0.75F);
  const float pq_domain = hdr_luminance_metrics::pq_encoded_luminance_from_rgb48(pq_s, pq_s, pq_s, AVCOL_TRC_SMPTE2084);

  const float hlg_domain = hdr_luminance_metrics::pq_encoded_luminance_from_rgb48(hlg_s, hlg_s, hlg_s, AVCOL_TRC_ARIB_STD_B67);

  if (!near(pq_domain, hlg_domain, 0.01F)) {
    return fail("PQ vs HLG equivalent neutral must match PQ(Y) metric domain");
  }

  return EXIT_SUCCESS;
}

int test_mixed_transfer_compare() {
  FrameHolder pq(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder hlg(32, 32, AVCOL_TRC_ARIB_STD_B67);
  hlg.fill_neutral(hlg_sample(0.75F));  // approximately 203 nits at the HLG reference peak
  pq.fill_neutral_pq(203.0F);

  const auto matched = hdr_luminance_metrics::compare_rgb48_crops(*pq.frame, *hlg.frame, 32, 32);
  if (!matched.ok || (matched.psnr != "inf" && std::atof(matched.psnr.c_str()) < 70.0) || std::atof(matched.ssim.c_str()) < 0.9999) {
    return fail("matched PQ and HLG patches must agree in the shared luminance domain");
  }

  pq.fill_neutral_pq(137.946F);
  const auto at_600 = hdr_luminance_metrics::compare_rgb48_crops(*pq.frame, *hlg.frame, 32, 32, {{}, {100, hdr_color::HlgReference(600)}});

  if (!at_600.ok || (at_600.psnr != "inf" && std::atof(at_600.psnr.c_str()) < 80.0) || std::atof(at_600.ssim.c_str()) < 0.9999) {
    return fail("75% HLG at a 600-nit peak should match 138-nit PQ");
  }

  const auto different_peaks = hdr_luminance_metrics::compare_rgb48_crops(*hlg.frame, *hlg.frame, 32, 32, {{}, {100, hdr_color::HlgReference(600)}});
  const float expected = -20.0F * std::log10(hdr_color::linear_nits_to_pq_signal(203.147F) - hdr_color::linear_nits_to_pq_signal(137.946F));

  if (!different_peaks.ok || !near(std::atof(different_peaks.psnr.c_str()), expected, 0.01F)) {
    return fail("identical HLG signal at different peaks");
  }

  pq.fill_neutral_pq(228.0F);
  const auto offset = hdr_luminance_metrics::compare_rgb48_crops(*pq.frame, *hlg.frame, 32, 32);
  const auto swap = hdr_luminance_metrics::compare_rgb48_crops(*hlg.frame, *pq.frame, 32, 32);

  const float expected_psnr = -20.0F * std::log10(hdr_color::linear_nits_to_pq_signal(228.0F) - hdr_color::linear_nits_to_pq_signal(203.0F));

  if (!offset.ok || !swap.ok || !near(std::atof(offset.psnr.c_str()), expected_psnr, 0.3F) || offset.psnr != swap.psnr || offset.ssim != swap.ssim) {
    return fail("mixed transfer PSNR must reflect the known luminance offset and be swap-symmetric");
  }

  return EXIT_SUCCESS;
}

int test_sdr_midgray_reference_white() {
  FrameHolder sdr(32, 32, AVCOL_TRC_BT709);
  FrameHolder pq(32, 32, AVCOL_TRC_SMPTE2084);

  sdr.fill_neutral(32768);
  pq.fill_neutral_pq(38.46F);

  const auto match = hdr_luminance_metrics::compare_rgb48_crops(*sdr.frame, *pq.frame, 32, 32, {{203}, {203}});
  const auto swap = hdr_luminance_metrics::compare_rgb48_crops(*pq.frame, *sdr.frame, 32, 32, {{203}, {203}});
  const auto darker = hdr_luminance_metrics::compare_rgb48_crops(*sdr.frame, *pq.frame, 32, 32);

  if (!match.ok || !swap.ok || !darker.ok || match.psnr != swap.psnr || match.ssim != swap.ssim || (match.psnr != "inf" && std::atof(match.psnr.c_str()) < 75.0) || std::atof(darker.psnr.c_str()) > 40.0) {
    return fail("SDR midgray must match 38.46 nits at 203-nit white, but not at 100-nit white");
  }

  const struct {
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
    float midgray_nits;
  } inputs[] = {
      {AVCOL_TRC_BT2020_10, AVCOL_PRI_BT2020, 38.4627F},
      {AVCOL_TRC_BT2020_12, AVCOL_PRI_BT2020, 38.4627F},
      {AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709, 44.1819F},
      {AVCOL_TRC_LINEAR, AVCOL_PRI_SMPTE432, 101.5015F},
  };

  for (const auto& input : inputs) {
    sdr.frame->color_trc = input.trc;
    sdr.frame->color_primaries = input.primaries;
    pq.fill_neutral_pq(input.midgray_nits);

    const auto scores = hdr_luminance_metrics::compare_rgb48_crops(*pq.frame, *sdr.frame, 32, 32, {{}, {203}});

    if (!scores.ok || (scores.psnr != "inf" && std::atof(scores.psnr.c_str()) < 75.0) || std::atof(scores.ssim.c_str()) < 0.999) {
      return fail("SDR midgray at 203-nit white must match the equivalent PQ sample");
    }
  }

  const auto hdr_only = hdr_luminance_metrics::compare_rgb48_crops(*pq.frame, *pq.frame, 32, 32, {{203, hdr_color::HlgReference(400)}, {}});

  if (!hdr_only.ok || hdr_only.psnr != "inf") {
    return fail("SDR white must not change HDR-only comparisons");
  }

  return EXIT_SUCCESS;
}

int test_srgb_midgray() {
  FrameHolder still(32, 32, AVCOL_TRC_IEC61966_2_1);
  FrameHolder pq(32, 32, AVCOL_TRC_SMPTE2084);

  still.fill_neutral(32768);
  pq.fill_neutral_pq(21.404F);

  const auto m = hdr_luminance_metrics::compare_rgb48_crops(*still.frame, *pq.frame, 32, 32);
  if (!m.ok || (m.psnr != "inf" && std::atof(m.psnr.c_str()) < 75.0)) {
    return fail("sRGB midpoint must use its EOTF, not the BT.1886 video curve");
  }

  return EXIT_SUCCESS;
}

int test_sd_red_primaries() {
  FrameHolder pal(32, 32, AVCOL_TRC_SMPTE170M), ntsc(32, 32, AVCOL_TRC_SMPTE170M), pq(32, 32, AVCOL_TRC_SMPTE2084);
  pal.frame->color_primaries = AVCOL_PRI_BT470BG;
  ntsc.frame->color_primaries = AVCOL_PRI_SMPTE170M;

  // Mark saturated red with the same RGB codes but different primaries.
  for (auto* src : {pal.frame, ntsc.frame}) {
    for (int y = 0; y < src->height; ++y) {
      auto* row = reinterpret_cast<uint16_t*>(src->data[0] + y * src->linesize[0]);

      for (int x = 0; x < src->width; ++x) {
        row[3 * x] = 65535;
        row[3 * x + 1] = row[3 * x + 2] = 0;
      }
    }
  }

  const auto p = hdr_color::hdr_rgb48_pixel_photometry(65535, 0, 0, pal.frame->color_trc, {}, pal.frame->color_primaries);
  const auto n = hdr_color::hdr_rgb48_pixel_photometry(65535, 0, 0, ntsc.frame->color_trc, {}, ntsc.frame->color_primaries);

  if (!near(p.y_bt2020_nits, 22.2004F, .02F) || !near(n.y_bt2020_nits, 21.2376F, .02F)) {
    return fail("PAL and NTSC red must use their own distinct color primaries");
  }

  pq.fill_neutral_pq(22.2004F);
  const auto mp = hdr_luminance_metrics::compare_rgb48_crops(*pal.frame, *pq.frame, 32, 32);
  const auto mn = hdr_luminance_metrics::compare_rgb48_crops(*pq.frame, *ntsc.frame, 32, 32);

  if (!mp.ok || !mn.ok || (mp.psnr != "inf" && std::atof(mp.psnr.c_str()) < 75.0) || std::atof(mn.psnr.c_str()) > 60.0) {
    return fail("mixed SD/PQ luminance metrics must distinguish the 625- and 525-line gamuts");
  }

  const auto g = hdr_color::hdr_rgb48_pixel_photometry(32768, 32768, 32768, AVCOL_TRC_GAMMA28, {}, AVCOL_PRI_BT470BG);

  if (!near(g.y_bt2020_nits, 14.36F, .03F)) {
    return fail("explicit legacy gamma 2.8 must not be interpreted as BT.1886");
  }

  return EXIT_SUCCESS;
}

int test_small_image_ssim_fail_closed() {
  FrameHolder left(4, 4, AVCOL_TRC_SMPTE2084);
  FrameHolder right(4, 4, AVCOL_TRC_SMPTE2084);

  left.fill_neutral_pq(100.0F);
  right.fill_neutral_pq(100.0F);

  std::vector<float> l(16, 0.5F);
  std::vector<float> r(16, 0.5F);

  const std::string ssim = hdr_luminance_metrics::pq_luminance_ssim(l.data(), r.data(), 4, 4);
  if (ssim != "n/a") {
    return fail("4x4 SSIM must be n/a");
  }

  const auto m = hdr_luminance_metrics::compare_rgb48_crops(*left.frame, *right.frame, 4, 4);
  if (!m.ok || m.ssim != "n/a") {
    return fail("small crop SSIM fail closed");
  }

  if (m.psnr != "inf") {
    return fail("small identical crop PSNR still inf");
  }

  return EXIT_SUCCESS;
}

int test_invalid_transfer() {
  FrameHolder left(16, 16, AVCOL_TRC_UNSPECIFIED);
  FrameHolder right(16, 16, AVCOL_TRC_SMPTE2084);

  left.fill_neutral_pq(100.0F);
  right.fill_neutral_pq(100.0F);

  const auto m = hdr_luminance_metrics::compare_rgb48_crops(*left.frame, *right.frame, 16, 16);
  if (m.ok || m.error.find("transfer=unknown, primaries=unknown, matrix=unknown") == std::string::npos) {
    return fail("invalid transfer must identify the rejected color tags");
  }

  return EXIT_SUCCESS;
}

int test_sdr_regression_pq_helper() {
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
      {"identical", test_identical_pairs},
      {"distortion", test_known_distortion},
      {"symmetry", test_symmetry},
      {"colored_luma", test_colored_luminance_domain},
      {"pq_hlg_equiv", test_pq_hlg_equivalent_neutral_metric_domain},
      {"mixed_transfer", test_mixed_transfer_compare},
      {"sdr_midgray", test_sdr_midgray_reference_white},
      {"srgb_midgray", test_srgb_midgray},
      {"sd_primaries", test_sd_red_primaries},
      {"small_ssim", test_small_image_ssim_fail_closed},
      {"invalid_trc", test_invalid_transfer},
      {"sdr_regression", test_sdr_regression_pq_helper},
  };

  for (const auto& c : cases) {
    if (c.fn() != EXIT_SUCCESS) {
      std::cerr << "in " << c.name << "\n";
      return EXIT_FAILURE;
    }
  }

  std::cout << "test_hdr_luminance_metrics: OK\n";
  std::cout << "  domain: BT.2020 Y nits -> PQ signal [0,1]; PSNR peak=1; SSIM 8x8/stride4; sample cap ~1080p\n";
  std::cout << "  interactive PQ luminance metrics on macOS/Windows: hardware-unverified\n";

  return EXIT_SUCCESS;
}
