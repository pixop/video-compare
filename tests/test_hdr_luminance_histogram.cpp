#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_waveform.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
extern "C" {
#include <libavutil/imgutils.h>
}

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

constexpr long double kPqM1 = 2610.0L / 16384.0L;
constexpr long double kPqM2 = 2523.0L / 32.0L;
constexpr long double kPqC1 = 3424.0L / 4096.0L;
constexpr long double kPqC2 = 2413.0L / 128.0L;
constexpr long double kPqC3 = 2392.0L / 128.0L;
constexpr long double kPqMaxNits = 10000.0L;

long double oracle_nits_to_pq(const long double nits) {
  const long double y = std::max(0.0L, nits) / kPqMaxNits;
  const long double ym = std::pow(y, kPqM1);
  return std::pow((kPqC1 + kPqC2 * ym) / (1.0L + kPqC3 * ym), kPqM2);
}

long double oracle_pq_to_nits(const long double pq) {
  const long double p = std::max(0.0L, pq);
  const long double pm = std::pow(p, 1.0L / kPqM2);
  const long double num = std::max(pm - kPqC1, 0.0L);
  const long double den = kPqC2 - kPqC3 * pm;
  return (den > 0.0L) ? (kPqMaxNits * std::pow(num / den, 1.0L / kPqM1)) : 0.0L;
}

uint16_t pq_sample(const float nits) {
  const float pq = hdr_color::linear_nits_to_pq_signal(nits);
  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, pq)) * 65535.0F));
}

struct FrameHolder {
  AVFrame* frame{nullptr};

  explicit FrameHolder(const int w, const int h, const AVColorTransferCharacteristic trc, const AVColorPrimaries primaries = AVCOL_PRI_BT2020) {
    frame = av_frame_alloc();
    frame->width = w;
    frame->height = h;
    frame->format = AV_PIX_FMT_RGB48LE;
    frame->color_trc = trc;
    frame->color_primaries = primaries;
    frame->color_range = AVCOL_RANGE_JPEG;
    av_frame_get_buffer(frame, 32);
  }

  ~FrameHolder() { av_frame_free(&frame); }

  void fill_neutral_pq(const float nits) {
    const uint16_t s = pq_sample(nits);
    for (int y = 0; y < frame->height; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);
      for (int x = 0; x < frame->width; ++x) {
        row[x * 3 + 0] = s;
        row[x * 3 + 1] = s;
        row[x * 3 + 2] = s;
      }
    }
  }
};

float independent_bt2020_y_pq(const uint16_t r, const uint16_t g, const uint16_t b) {
  const float lr = hdr_color::pq_rgb48_full_range_sample_to_nits(r);
  const float lg = hdr_color::pq_rgb48_full_range_sample_to_nits(g);
  const float lb = hdr_color::pq_rgb48_full_range_sample_to_nits(b);
  return hdr_color::bt2020_photometric_luminance_nits(lr, lg, lb);
}

float independent_bt2020_y_hlg(const uint16_t r, const uint16_t g, const uint16_t b) {
  const float* lut = hdr_color::hdr_rgb48_linearization_lut(AVCOL_TRC_ARIB_STD_B67);
  const float ys = hdr_color::bt2020_photometric_luminance_nits(lut[r], lut[g], lut[b]);
  const float y_pos = std::max(ys, 0.0F);
  const float gain = hdr_color::kHlgReferencePeakNits * std::pow(y_pos, hdr_color::kHlgSystemGamma - 1.0F);
  return gain * ys;
}

int test_bin_boundaries() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  const auto& mins = hdr_luminance_histogram::bin_min_nits_inclusive();
  for (int i = 0; i < hdr_luminance_histogram::kBinCount; ++i) {
    const long double expected = oracle_pq_to_nits(static_cast<long double>(i) / static_cast<long double>(hdr_luminance_histogram::kBinCount));
    if (std::fabs(static_cast<double>(expected - mins[static_cast<size_t>(i)])) > 0.05) {
      return fail("bin min nits mismatch at " + std::to_string(i));
    }
  }
  for (int b = 0; b < hdr_luminance_histogram::kBinCount; ++b) {
    const long double pq0 = static_cast<long double>(b) / static_cast<long double>(hdr_luminance_histogram::kBinCount);
    const long double pq1 = static_cast<long double>(b + 1) / static_cast<long double>(hdr_luminance_histogram::kBinCount);
    const long double pq_mid = (pq0 + pq1) * 0.5L;
    const long double nits = oracle_pq_to_nits(pq_mid);
    if (hdr_luminance_histogram::bin_index_for_display_nits(static_cast<float>(nits)) != b) {
      return fail("interior bin mismatch at " + std::to_string(b));
    }
  }
  if (hdr_luminance_histogram::bin_index_for_display_nits(0.0F) != 0) {
    return fail("black bin");
  }
  if (hdr_luminance_histogram::bin_index_for_display_nits(10000.0F) != 255) {
    return fail("10k bin");
  }
  if (hdr_luminance_histogram::bin_index_for_display_nits(20000.0F) != 255) {
    return fail("above range bin");
  }
  const float boundary = static_cast<float>(oracle_pq_to_nits(1.0L / static_cast<long double>(hdr_luminance_histogram::kBinCount)));
  if (hdr_luminance_histogram::bin_index_for_display_nits(boundary - 1e-4F) != 0) {
    return fail("lower side of first interior boundary");
  }
  if (hdr_luminance_histogram::bin_index_for_display_nits(boundary) != 1) {
    return fail("upper-bin tie at interior boundary");
  }
  return EXIT_SUCCESS;
}

int test_counts_and_mixtures() {
  FrameHolder frame(4, 4, AVCOL_TRC_SMPTE2084);
  const uint16_t a = pq_sample(50.0F);
  const uint16_t b = pq_sample(400.0F);
  for (int y = 0; y < 4; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    for (int x = 0; x < 4; ++x) {
      const uint16_t s = ((x + y) % 2 == 0) ? a : b;
      row[x * 3 + 0] = s;
      row[x * 3 + 1] = s;
      row[x * 3 + 2] = s;
    }
  }
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(4, 4, 0, 0, 4, 4);
  hdr_luminance_histogram::PaneHistogram pane;
  hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, horizon, ConversionFit::Stretch, 4, 4, AVCOL_TRC_SMPTE2084, pane);
  if (pane.valid_total != 16) {
    return fail("mixture valid total");
  }
  uint64_t sum = 0;
  for (uint64_t c : pane.bins) {
    sum += c;
  }
  if (sum != pane.valid_total) {
    return fail("counts must sum to valid total");
  }
  const int bin_a = hdr_luminance_histogram::bin_index_for_display_nits(50.0F);
  const int bin_b = hdr_luminance_histogram::bin_index_for_display_nits(400.0F);
  if (pane.bins[static_cast<size_t>(bin_a)] != 8 || pane.bins[static_cast<size_t>(bin_b)] != 8) {
    return fail("hand-counted 50/50 mixture");
  }
  const float pct_a = hdr_luminance_histogram::percent_of_valid(pane.bins[static_cast<size_t>(bin_a)], pane.valid_total);
  const float pct_b = hdr_luminance_histogram::percent_of_valid(pane.bins[static_cast<size_t>(bin_b)], pane.valid_total);
  if (std::fabs(pct_a + pct_b - 100.0F) > 1e-4F) {
    return fail("percentages sum");
  }
  return EXIT_SUCCESS;
}

int test_transfer_equivalence() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  const float target_nits = 203.0F;
  const uint16_t pq_s = pq_sample(target_nits);
  float hlg_signal = 0.25F;
  for (int i = 0; i < 40; ++i) {
    FrameHolder hlg(1, 1, AVCOL_TRC_ARIB_STD_B67);
    const uint16_t hs = static_cast<uint16_t>(std::lround(hlg_signal * 65535.0F));
    uint16_t* row = reinterpret_cast<uint16_t*>(hlg.frame->data[0]);
    row[0] = row[1] = row[2] = hs;
    const float yn = independent_bt2020_y_hlg(hs, hs, hs);
    hlg_signal += (target_nits - yn) * 0.05F;
    if (std::fabs(yn - target_nits) < 0.5F) {
      const int pq_bin = hdr_luminance_histogram::bin_index_for_display_nits(independent_bt2020_y_pq(pq_s, pq_s, pq_s));
      const int hlg_bin = hdr_luminance_histogram::bin_index_for_display_nits(yn);
      if (pq_bin != hlg_bin) {
        return fail("PQ/HLG equivalent luminance bin mismatch");
      }
      return EXIT_SUCCESS;
    }
  }
  return fail("HLG equivalence search did not converge");
}

int test_roi_independent_of_size() {
  FrameHolder frame(8, 8, AVCOL_TRC_SMPTE2084);
  frame.fill_neutral_pq(100.0F);
  hdr_luminance_histogram::PaneHistogram small;
  hdr_luminance_histogram::PaneHistogram large;
  const auto h8 = hdr_luminance_waveform::shared_waveform_horizon(8, 8, 0, 0, 8, 8);
  const auto h4 = hdr_luminance_waveform::shared_waveform_horizon(8, 8, 0, 0, 4, 4);
  hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, h8, ConversionFit::Stretch, 8, 8, AVCOL_TRC_SMPTE2084, small);
  hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, h4, ConversionFit::Stretch, 8, 8, AVCOL_TRC_SMPTE2084, large);
  const int bin = hdr_luminance_histogram::bin_index_for_display_nits(100.0F);
  const float pct_small = hdr_luminance_histogram::percent_of_valid(small.bins[static_cast<size_t>(bin)], small.valid_total);
  const float pct_large = hdr_luminance_histogram::percent_of_valid(large.bins[static_cast<size_t>(bin)], large.valid_total);
  if (std::fabs(pct_small - 100.0F) > 1e-4F || std::fabs(pct_large - 100.0F) > 1e-4F || std::fabs(pct_small - pct_large) > 1e-4F) {
    return fail("uniform content must yield identical percentages across ROI sizes");
  }
  return EXIT_SUCCESS;
}

int test_optimized_matches_scalar() {
  FrameHolder frame(17, 13, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < frame.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    for (int x = 0; x < frame.frame->width; ++x) {
      const float nits = 20.0F + static_cast<float>((x * 3 + y * 5) % 200);
      const uint16_t s = pq_sample(nits);
      row[x * 3 + 0] = s;
      row[x * 3 + 1] = s;
      row[x * 3 + 2] = s;
    }
  }
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(17, 13, 0, 0, 17, 13);
  hdr_luminance_histogram::PaneHistogram scalar;
  hdr_luminance_histogram::PaneHistogram optimized;
  hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, scalar);
  hdr_luminance_histogram::accumulate_pane_histogram_optimized(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, optimized);
  if (scalar.bins != optimized.bins || scalar.valid_total != optimized.valid_total) {
    return fail("optimized path must match scalar bins");
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(const int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "--benchmark") {
    std::cerr << "Benchmark requires full build with linked binary; run docs/benchmark_hdr_histogram.md recipe on CI hardware.\n";
    return EXIT_SUCCESS;
  }
  if (test_bin_boundaries() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_counts_and_mixtures() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_transfer_equivalence() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_roi_independent_of_size() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_optimized_matches_scalar() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  std::cout << "test_hdr_luminance_histogram: OK\n";
  return EXIT_SUCCESS;
}