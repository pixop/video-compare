#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_luminance_waveform.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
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
  const float y_scene = hdr_color::kBt2020LumaCoeffR * lut[r] + hdr_color::kBt2020LumaCoeffG * lut[g] + hdr_color::kBt2020LumaCoeffB * lut[b];
  return hdr_luminance_scope_row::hlg_scene_luminance_to_display_nits(y_scene);
}

// Smallest finite float that is not below the exact nits value. Nearest-even cast is not this threshold.
float first_float_at_or_above(const long double exact_nits) {
  if (exact_nits <= 0.0L) {
    return 0.0F;
  }
  // Materialize the binary32 rounding before promoting back to wider precision,
  // including when the translation unit is built with -Ofast.
  const volatile float rounded = static_cast<float>(exact_nits);
  const float as_float = rounded;
  if (std::isfinite(as_float) && static_cast<long double>(as_float) >= exact_nits) {
    return as_float;
  }
  return std::nextafter(as_float, std::numeric_limits<float>::max());
}

int test_bin_boundaries() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  const auto& mins = hdr_luminance_histogram::bin_min_nits_inclusive();
  for (int i = 0; i < hdr_luminance_histogram::kBinCount; ++i) {
    const long double expected = oracle_pq_to_nits(static_cast<long double>(i) / static_cast<long double>(hdr_luminance_histogram::kBinCount));
    if (mins[static_cast<size_t>(i)] != first_float_at_or_above(expected)) {
      return fail("bin min must be the first float at or above the exact PQ edge at " + std::to_string(i));
    }
  }
  for (int b = 0; b < hdr_luminance_histogram::kBinCount; ++b) {
    const long double pq_mid = (static_cast<long double>(b) + 0.5L) / hdr_luminance_histogram::kBinCount;
    const float inside = static_cast<float>(oracle_pq_to_nits(pq_mid));
    if (hdr_luminance_histogram::bin_index_for_display_nits(inside) != b) {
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
  for (int edge = 1; edge < hdr_luminance_histogram::kBinCount; ++edge) {
    const long double pq_edge = static_cast<long double>(edge) / static_cast<long double>(hdr_luminance_histogram::kBinCount);
    const long double exact = oracle_pq_to_nits(pq_edge);
    const float upper = first_float_at_or_above(exact);
    const float lower = std::nextafter(upper, 0.0F);
    if (!(static_cast<long double>(lower) < exact) || !(static_cast<long double>(upper) >= exact)) {
      return fail("bounding floats must bracket the exact PQ edge at " + std::to_string(edge));
    }
    if (hdr_luminance_histogram::bin_index_for_display_nits(lower) != edge - 1) {
      return fail("float below exact PQ edge must stay in the lower bin at edge " + std::to_string(edge));
    }
    if (hdr_luminance_histogram::bin_index_for_display_nits(upper) != edge) {
      return fail("first float at or above exact PQ edge must use the upper bin at edge " + std::to_string(edge));
    }
    const volatile float rounded_nearest = static_cast<float>(exact);
    const float nearest = rounded_nearest;
    const int nearest_bin = (static_cast<long double>(nearest) < exact) ? (edge - 1) : edge;
    if (hdr_luminance_histogram::bin_index_for_display_nits(nearest) != nearest_bin) {
      return fail("nearest float is not automatically the upper bin at edge " + std::to_string(edge));
    }
  }
  return EXIT_SUCCESS;
}

int test_shared_percent_ceiling() {
  hdr_luminance_histogram::HistogramData data;
  data.left.valid_total = 100;
  data.left.bins[10] = 5;
  data.right.valid_total = 100;
  data.right.bins[20] = 2;
  if (hdr_luminance_histogram::shared_percent_axis_ceiling(data) != 5.0F) {
    return fail("shared percent ceiling must cover the larger pane peak");
  }
  data.left.valid_total = 0;
  data.right.valid_total = 0;
  if (hdr_luminance_histogram::shared_percent_axis_ceiling(data) != 100.0F) {
    return fail("both-empty ceiling must be 100%");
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
  hdr_color::ensure_hlg_rgb48_lut_initialized();
  const uint16_t pq_s = pq_sample(203.0F);
  const uint16_t hlg_s = static_cast<uint16_t>(std::lround(0.75F * 65535.0F));
  const float pq_y = independent_bt2020_y_pq(pq_s, pq_s, pq_s);
  const float hlg_y = independent_bt2020_y_hlg(hlg_s, hlg_s, hlg_s);
  if (std::fabs(pq_y - hlg_y) > 6.0F) {
    return fail("PQ/HLG reference-neutral luminance mismatch");
  }
  const int pq_bin = hdr_luminance_histogram::bin_index_for_display_nits(pq_y);
  const int hlg_bin = hdr_luminance_histogram::bin_index_for_display_nits(hlg_y);
  if (pq_bin != hlg_bin) {
    return fail("PQ/HLG equivalent luminance bin mismatch");
  }
  return EXIT_SUCCESS;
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

int test_native_padding_excluded() {
  FrameHolder frame(32, 32, AVCOL_TRC_SMPTE2084);
  frame.fill_neutral_pq(10.0F);
  uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0]);
  const uint16_t bright = pq_sample(4000.0F);
  row[0] = bright;
  row[1] = bright;
  row[2] = bright;
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(32, 32, 0, 0, 32, 32);
  hdr_luminance_histogram::PaneHistogram pane;
  hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, horizon, ConversionFit::Native, 8, 8, AVCOL_TRC_SMPTE2084, pane);
  if (pane.valid_total != 64) {
    return fail("native padding must be excluded from the histogram count");
  }
  const int bright_bin = hdr_luminance_histogram::bin_index_for_display_nits(4000.0F);
  if (pane.bins[static_cast<size_t>(bright_bin)] != 0) {
    return fail("bright padding pixel must not enter a histogram bin");
  }
  return EXIT_SUCCESS;
}

int test_transfer_accumulation() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();
  const struct Case {
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
    uint16_t sample;
  } cases[] = {
      {AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, pq_sample(120.0F)},
      {AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020, static_cast<uint16_t>(std::lround(0.5F * 65535.0F))},
      {AVCOL_TRC_BT709, AVCOL_PRI_BT709, static_cast<uint16_t>(std::lround(0.4F * 65535.0F))},
  };
  for (const Case& c : cases) {
    FrameHolder frame(2, 2, c.trc, c.primaries);
    for (int y = 0; y < 2; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
      for (int x = 0; x < 2; ++x) {
        row[x * 3 + 0] = c.sample;
        row[x * 3 + 1] = c.sample;
        row[x * 3 + 2] = c.sample;
      }
    }
    const auto photo = hdr_color::hdr_rgb48_pixel_photometry(c.sample, c.sample, c.sample, c.trc, hdr_color::kHlgReferencePeakNits, hdr_color::kDefaultSdrWhiteNits, c.primaries);
    if (!photo.valid) {
      return fail("transfer photometry oracle");
    }
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(2, 2, 0, 0, 2, 2);
    hdr_luminance_histogram::PaneHistogram pane;
    hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, horizon, ConversionFit::Stretch, 2, 2, c.trc, pane);
    const int bin = hdr_luminance_histogram::bin_index_for_display_nits(photo.y_bt2020_nits);
    if (pane.valid_total != 4 || pane.bins[static_cast<size_t>(bin)] != 4) {
      return fail(std::string("histogram bins must match photometry for ") + hdr_color::native_hdr_transfer_label(c.trc));
    }
  }
  return EXIT_SUCCESS;
}

int test_scalar_baseline_matches_optimized() {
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
  hdr_luminance_histogram::accumulate_pane_histogram_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, scalar);
  hdr_luminance_histogram::accumulate_pane_histogram_optimized(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, optimized);
  if (scalar.bins != optimized.bins || scalar.valid_total != optimized.valid_total) {
    return fail("optimized path must match scalar bins");
  }
  return EXIT_SUCCESS;
}

void fill_pattern(FrameHolder& frame, const int seed) {
  for (int y = 0; y < frame.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    for (int x = 0; x < frame.frame->width; ++x) {
      const float nits = 5.0F + static_cast<float>((x * 7 + y * 11 + seed) % 950);
      const uint16_t s = pq_sample(nits);
      row[x * 3 + 0] = s;
      row[x * 3 + 1] = s;
      row[x * 3 + 2] = s;
    }
  }
}

int64_t median_us(std::vector<int64_t>& samples) {
  if (samples.empty()) {
    return 0;
  }
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

int run_benchmark() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();
  struct Case {
    const char* label;
    AVColorTransferCharacteristic trc;
  };
  const Case cases[]{{"PQ", AVCOL_TRC_SMPTE2084}, {"HLG", AVCOL_TRC_ARIB_STD_B67}, {"SDR", AVCOL_TRC_BT709}};
  const int sizes[][2]{{1920, 1080}, {3840, 2160}};
  constexpr int kWarmup = 2;
  constexpr int kTimed = 5;
  std::cout << "HDR histogram CPU benchmark (compute_histogram_data, full-frame ROI, both panes)\n";
  for (const auto& size : sizes) {
    for (const auto& c : cases) {
      FrameHolder left(size[0], size[1], c.trc);
      FrameHolder right(size[0], size[1], c.trc);
      fill_pattern(left, 1);
      fill_pattern(right, 2);
      const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(size[0], size[1], 0, 0, size[0], size[1]);
      hdr_luminance_histogram::PaneHistogram scalar_left;
      hdr_luminance_histogram::PaneHistogram scalar_right;
      hdr_luminance_histogram::PaneHistogram opt_left;
      hdr_luminance_histogram::PaneHistogram opt_right;
      for (int i = 0; i < kWarmup; ++i) {
        hdr_luminance_histogram::accumulate_pane_histogram_scalar_baseline(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, scalar_left);
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, opt_right);
      }
      std::vector<int64_t> scalar_us;
      std::vector<int64_t> opt_us;
      for (int i = 0; i < kTimed; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        hdr_luminance_histogram::accumulate_pane_histogram_scalar_baseline(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, scalar_left);
        hdr_luminance_histogram::accumulate_pane_histogram_scalar_baseline(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, scalar_right);
        scalar_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        const auto u0 = std::chrono::steady_clock::now();
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, opt_left);
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, opt_right);
        opt_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - u0).count());
      }
      if (scalar_left.bins != opt_left.bins || scalar_right.bins != opt_right.bins) {
        return fail("benchmark paths disagree on bins");
      }
      const auto spread = [](const std::vector<int64_t>& samples) {
        const auto mm = std::minmax_element(samples.begin(), samples.end());
        return std::to_string(*mm.second - *mm.first);
      };
      std::cout << size[0] << "x" << size[1] << " " << c.label << " scalar_median_us=" << median_us(scalar_us) << " scalar_spread_us=" << spread(scalar_us)
                << " optimized_median_us=" << median_us(opt_us) << " optimized_spread_us=" << spread(opt_us) << "\n";
    }
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(const int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "--benchmark") {
    return run_benchmark();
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
  if (test_native_padding_excluded() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_transfer_accumulation() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_shared_percent_ceiling() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_scalar_baseline_matches_optimized() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  std::cout << "test_hdr_luminance_histogram: OK\n";
  return EXIT_SUCCESS;
}