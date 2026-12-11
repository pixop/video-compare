#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_luminance_waveform.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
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

bool pane_histograms_equal(const hdr_luminance_histogram::PaneHistogram& a, const hdr_luminance_histogram::PaneHistogram& b) {
  return a.bins == b.bins && a.valid_total == b.valid_total;
}

bool bins_sum_to_valid(const hdr_luminance_histogram::PaneHistogram& pane) {
  uint64_t sum = 0;
  for (const uint64_t c : pane.bins) {
    sum += c;
  }
  return sum == pane.valid_total;
}

bool dispatch_slots_are(const int active) {
  const auto& slots = hdr_luminance_histogram::last_histogram_dispatch_slots();
  for (int i = 0; i < 4; ++i) {
    const uint8_t expect = (i < active) ? 1 : 0;
    if (slots[static_cast<size_t>(i)] != expect) {
      return false;
    }
  }
  return true;
}

int expected_active_slots(const int rows, const int requested_workers) {
  if (requested_workers < 2 || rows <= 0) {
    return 0;
  }
  const int pool = std::min(requested_workers, 4);
  return std::min(pool, rows);
}

int test_parallel_matches_serial_row_scan() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();
  const int worker_counts[] = {1, 2, 4, 8, 32};
  const struct TransferCase {
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
    void (*fill)(FrameHolder&);
  } transfers[] = {
      {AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, [](FrameHolder& f) {
         for (int y = 0; y < f.frame->height; ++y) {
           uint16_t* row = reinterpret_cast<uint16_t*>(f.frame->data[0] + y * f.frame->linesize[0]);
           for (int x = 0; x < f.frame->width; ++x) {
             const float nits = 20.0F + static_cast<float>((x * 3 + y * 5) % 200);
             const uint16_t s = pq_sample(nits);
             row[x * 3 + 0] = s;
             row[x * 3 + 1] = static_cast<uint16_t>(s + 100);
             row[x * 3 + 2] = static_cast<uint16_t>(s / 2);
           }
         }
       }},
      {AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020, [](FrameHolder& f) {
         for (int y = 0; y < f.frame->height; ++y) {
           uint16_t* row = reinterpret_cast<uint16_t*>(f.frame->data[0] + y * f.frame->linesize[0]);
           for (int x = 0; x < f.frame->width; ++x) {
             const uint16_t s = static_cast<uint16_t>((x * 97 + y * 41) % 65536);
             row[x * 3 + 0] = s;
             row[x * 3 + 1] = static_cast<uint16_t>((s + 12000) % 65536);
             row[x * 3 + 2] = static_cast<uint16_t>((s / 3) % 65536);
           }
         }
       }},
      {AVCOL_TRC_BT709, AVCOL_PRI_BT709, [](FrameHolder& f) {
         for (int y = 0; y < f.frame->height; ++y) {
           uint16_t* row = reinterpret_cast<uint16_t*>(f.frame->data[0] + y * f.frame->linesize[0]);
           for (int x = 0; x < f.frame->width; ++x) {
             const uint16_t s = static_cast<uint16_t>((x * 13 + y * 17) % 50000);
             row[x * 3 + 0] = s;
             row[x * 3 + 1] = s;
             row[x * 3 + 2] = static_cast<uint16_t>(std::min(65535, s + 2000));
           }
         }
       }},
  };
  for (const auto& tc : transfers) {
    FrameHolder frame(17, 13, tc.trc, tc.primaries);
    tc.fill(frame);
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(17, 13, 1, 2, 15, 11);
    hdr_luminance_histogram::PaneHistogram serial;
    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, tc.trc, serial);
    if (frame.frame->linesize[0] <= 17 * static_cast<int>(sizeof(uint16_t)) * 3) {
      return fail("fixture must use a padded row pitch");
    }
    const float white = tc.trc == AVCOL_TRC_BT709 ? 203.0F : hdr_color::kDefaultSdrWhiteNits;
    hdr_luminance_histogram::PaneHistogram serial_white;
    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, tc.trc, serial_white, white);
    for (const int workers : worker_counts) {
      hdr_luminance_histogram::PaneHistogram parallel;
      hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, tc.trc, parallel, workers, white);
      if (!pane_histograms_equal(serial_white, parallel) || !bins_sum_to_valid(parallel)) {
        return fail(std::string("parallel row scan must match serial for ") + hdr_color::native_hdr_transfer_label(tc.trc) + " workers=" + std::to_string(workers));
      }
      const int rows = 11;
      if (!dispatch_slots_are(expected_active_slots(rows, workers))) {
        return fail(std::string("dispatch slots must follow the worker request for ") + hdr_color::native_hdr_transfer_label(tc.trc) + " workers=" + std::to_string(workers));
      }
    }
    hdr_luminance_histogram::PaneHistogram policy;
    hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, tc.trc, policy);
    if (!pane_histograms_equal(serial, policy) || !dispatch_slots_are(0)) {
      return fail("production policy must stay serial below the row cutoff");
    }
  }
  FrameHolder large(64, 64, AVCOL_TRC_SMPTE2084);
  fill_pattern(large, 9);
  const auto big_horizon = hdr_luminance_waveform::shared_waveform_horizon(64, 64, 0, 0, 64, 64);
  hdr_luminance_histogram::PaneHistogram serial_big;
  hdr_luminance_histogram::PaneHistogram parallel_big;
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*large.frame, big_horizon, ConversionFit::Stretch, 64, 64, AVCOL_TRC_SMPTE2084, serial_big);
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*large.frame, big_horizon, ConversionFit::Stretch, 64, 64, AVCOL_TRC_SMPTE2084, parallel_big, 4);
  if (!pane_histograms_equal(serial_big, parallel_big) || !bins_sum_to_valid(parallel_big) || !dispatch_slots_are(4)) {
    return fail("forced parallel on 64 rows must match serial and use four slots");
  }
  FrameHolder odd(17, 13, AVCOL_TRC_SMPTE2084);
  fill_pattern(odd, 2);
  const auto odd_horizon = hdr_luminance_waveform::shared_waveform_horizon(17, 13, 1, 2, 15, 11);
  hdr_luminance_histogram::PaneHistogram odd_serial;
  hdr_luminance_histogram::PaneHistogram odd_parallel;
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*odd.frame, odd_horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, odd_serial);
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*odd.frame, odd_horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, odd_parallel, 4);
  if (!pane_histograms_equal(odd_serial, odd_parallel) || !dispatch_slots_are(4)) {
    return fail("odd clipped ROI must dispatch four slots and match serial");
  }
  FrameHolder native(32, 32, AVCOL_TRC_SMPTE2084);
  native.fill_neutral_pq(0.0F);
  uint16_t* pad = reinterpret_cast<uint16_t*>(native.frame->data[0]);
  const uint16_t bright = pq_sample(4000.0F);
  pad[0] = bright;
  pad[1] = bright;
  pad[2] = bright;
  const auto native_horizon = hdr_luminance_waveform::shared_waveform_horizon(32, 32, 0, 0, 32, 32);
  hdr_luminance_histogram::PaneHistogram native_serial;
  hdr_luminance_histogram::PaneHistogram native_parallel;
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*native.frame, native_horizon, ConversionFit::Native, 8, 8, AVCOL_TRC_SMPTE2084, native_serial);
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*native.frame, native_horizon, ConversionFit::Native, 8, 8, AVCOL_TRC_SMPTE2084, native_parallel, 4);
  if (native_parallel.valid_total != 64 || native_parallel.bins[0] != 64 || native_parallel.bins[static_cast<size_t>(hdr_luminance_histogram::bin_index_for_display_nits(4000.0F))] != 0 ||
      !pane_histograms_equal(native_serial, native_parallel) || !dispatch_slots_are(4)) {
    return fail("native padding must stay out of the histogram while valid black stays in bin 0");
  }
  FrameHolder left(9, 5, AVCOL_TRC_SMPTE2084);
  FrameHolder right(9, 5, AVCOL_TRC_BT709, AVCOL_PRI_BT709);
  fill_pattern(left, 1);
  for (int y = 0; y < right.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(right.frame->data[0] + y * right.frame->linesize[0]);
    for (int x = 0; x < right.frame->width; ++x) {
      const uint16_t s = static_cast<uint16_t>((x * 19 + y * 23) % 40000);
      row[x * 3 + 0] = s;
      row[x * 3 + 1] = static_cast<uint16_t>(std::min(65535, s + 1000));
      row[x * 3 + 2] = static_cast<uint16_t>(s / 2);
    }
  }
  const auto mixed_horizon = hdr_luminance_waveform::shared_waveform_horizon(9, 5, 0, 0, 9, 5);
  hdr_luminance_histogram::PaneHistogram left_serial;
  hdr_luminance_histogram::PaneHistogram right_serial;
  hdr_luminance_histogram::PaneHistogram left_parallel;
  hdr_luminance_histogram::PaneHistogram right_parallel;
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, mixed_horizon, ConversionFit::Stretch, 9, 5, AVCOL_TRC_SMPTE2084, left_serial);
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*right.frame, mixed_horizon, ConversionFit::Stretch, 9, 5, AVCOL_TRC_BT709, right_serial, 203.0F);
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*left.frame, mixed_horizon, ConversionFit::Stretch, 9, 5, AVCOL_TRC_SMPTE2084, left_parallel, 4);
  if (!pane_histograms_equal(left_serial, left_parallel) || !dispatch_slots_are(4)) {
    return fail("mixed left PQ pane must dispatch");
  }
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*right.frame, mixed_horizon, ConversionFit::Stretch, 9, 5, AVCOL_TRC_BT709, right_parallel, 4, 203.0F);
  if (!pane_histograms_equal(right_serial, right_parallel) || !bins_sum_to_valid(right_parallel) || !dispatch_slots_are(4)) {
    return fail("mixed SDR pane at non-default white must dispatch and match serial");
  }
  return EXIT_SUCCESS;
}

int test_parallel_invalid_and_padded_inputs() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  FrameHolder frame(32, 32, AVCOL_TRC_SMPTE2084);
  fill_pattern(frame, 4);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(32, 32, 0, 0, 32, 32);
  const auto empty_horizon = hdr_luminance_waveform::shared_waveform_horizon(32, 32, 40, 40, 8, 8);
  hdr_luminance_histogram::PaneHistogram clipped;
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*frame.frame, empty_horizon, ConversionFit::Stretch, 32, 32, AVCOL_TRC_SMPTE2084, clipped, 4);
  if (clipped.valid_total != 0 || !dispatch_slots_are(0)) {
    return fail("empty clipped intersection must yield zero valid samples without dispatch");
  }
  uint8_t* saved_plane = frame.frame->data[0];
  frame.frame->data[0] = nullptr;
  hdr_luminance_histogram::PaneHistogram null_data;
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 32, 32, AVCOL_TRC_SMPTE2084, null_data, 4);
  frame.frame->data[0] = saved_plane;
  if (null_data.valid_total != 0 || !dispatch_slots_are(0)) {
    return fail("null plane data must not accumulate samples or dispatch");
  }
  const int saved_format = frame.frame->format;
  frame.frame->format = AV_PIX_FMT_YUV420P;
  hdr_luminance_histogram::PaneHistogram wrong_format;
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 32, 32, AVCOL_TRC_SMPTE2084, wrong_format, 4);
  frame.frame->format = saved_format;
  if (wrong_format.valid_total != 0 || !dispatch_slots_are(0)) {
    return fail("wrong pixel format must stay empty without dispatch");
  }
  FrameHolder bad_trc(8, 8, AVCOL_TRC_SMPTE2084);
  bad_trc.fill_neutral_pq(80.0F);
  const auto bad_horizon = hdr_luminance_waveform::shared_waveform_horizon(8, 8, 0, 0, 8, 8);
  hdr_luminance_histogram::PaneHistogram unsupported;
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*bad_trc.frame, bad_horizon, ConversionFit::Stretch, 8, 8, AVCOL_TRC_UNSPECIFIED, unsupported, 4);
  if (unsupported.valid_total != 0 || !dispatch_slots_are(0)) {
    return fail("unsupported transfer must leave histogram empty without dispatch");
  }
  return EXIT_SUCCESS;
}

int test_parallel_stale_counts() {
  FrameHolder uneven(8, 5, AVCOL_TRC_SMPTE2084);
  FrameHolder shorter(8, 3, AVCOL_TRC_SMPTE2084);
  fill_pattern(uneven, 3);
  fill_pattern(shorter, 99);
  const auto uneven_horizon = hdr_luminance_waveform::shared_waveform_horizon(8, 5, 0, 0, 8, 5);
  const auto short_horizon = hdr_luminance_waveform::shared_waveform_horizon(8, 3, 0, 0, 8, 3);
  hdr_luminance_histogram::PaneHistogram first;
  hdr_luminance_histogram::PaneHistogram second;
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*uneven.frame, uneven_horizon, ConversionFit::Stretch, 8, 5, AVCOL_TRC_SMPTE2084, first, 4);
  if (!dispatch_slots_are(4) || !bins_sum_to_valid(first)) {
    return fail("five rows on a four-worker pool must use every slot");
  }
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*shorter.frame, short_horizon, ConversionFit::Stretch, 8, 3, AVCOL_TRC_SMPTE2084, second, 4);
  if (!dispatch_slots_are(3)) {
    return fail("three rows on a four-worker pool must leave the unused slot idle");
  }
  hdr_luminance_histogram::PaneHistogram serial_second;
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*shorter.frame, short_horizon, ConversionFit::Stretch, 8, 3, AVCOL_TRC_SMPTE2084, serial_second);
  if (!pane_histograms_equal(second, serial_second) || !bins_sum_to_valid(second)) {
    return fail("shorter job must clear partial counts from the longer split");
  }
  hdr_luminance_histogram::PaneHistogram policy;
  hdr_luminance_histogram::accumulate_pane_histogram(*shorter.frame, short_horizon, ConversionFit::Stretch, 8, 3, AVCOL_TRC_SMPTE2084, policy);
  if (!pane_histograms_equal(serial_second, policy) || !dispatch_slots_are(0)) {
    return fail("production policy on three rows must stay on the caller");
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
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, optimized);
  if (scalar.bins != optimized.bins || scalar.valid_total != optimized.valid_total) {
    return fail("serial row scan must match scalar bins on PQ");
  }
  hdr_luminance_histogram::PaneHistogram parallel;
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, AVCOL_TRC_SMPTE2084, parallel, 4);
  if (!pane_histograms_equal(optimized, parallel)) {
    return fail("parallel path must match serial row scan");
  }
  return EXIT_SUCCESS;
}

int test_production_policy_dispatches_above_cutoff() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  constexpr int kWidth = 512;
  constexpr int kHeight = 512;
  FrameHolder frame(kWidth, kHeight, AVCOL_TRC_SMPTE2084);
  fill_pattern(frame, 7);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
  hdr_luminance_histogram::PaneHistogram serial;
  hdr_luminance_histogram::PaneHistogram policy;
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*frame.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, AVCOL_TRC_SMPTE2084, serial);
  hdr_luminance_histogram::accumulate_pane_histogram(*frame.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, AVCOL_TRC_SMPTE2084, policy);
  const unsigned hc = std::thread::hardware_concurrency();
  const int budget = (hc == 0U) ? 1 : std::min(4, static_cast<int>(hc / 2));
  const int expect_slots = (budget >= 2) ? std::min(budget, kHeight) : 0;
  if (!pane_histograms_equal(serial, policy) || !bins_sum_to_valid(policy) || !dispatch_slots_are(expect_slots)) {
    return fail("production policy at the 512x512 cutoff must match serial and dispatch when the worker budget is at least two");
  }
  return EXIT_SUCCESS;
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
  std::cout << "HDR histogram CPU benchmark (both panes, full-frame ROI)\n";
  std::cout << "baseline=accumulate_pane_histogram_serial_row_scan candidate=accumulate_pane_histogram_optimized\n";
  for (const auto& size : sizes) {
    for (const auto& c : cases) {
      FrameHolder left(size[0], size[1], c.trc);
      FrameHolder right(size[0], size[1], c.trc);
      fill_pattern(left, 1);
      fill_pattern(right, 2);
      const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(size[0], size[1], 0, 0, size[0], size[1]);
      hdr_luminance_histogram::PaneHistogram base_left;
      hdr_luminance_histogram::PaneHistogram base_right;
      hdr_luminance_histogram::PaneHistogram cand_left;
      hdr_luminance_histogram::PaneHistogram cand_right;
      for (int i = 0; i < kWarmup; ++i) {
        hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, base_left);
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, cand_right);
      }
      std::vector<int64_t> base_us;
      std::vector<int64_t> cand_us;
      for (int i = 0; i < kTimed; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, base_left);
        hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, base_right);
        base_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        const auto u0 = std::chrono::steady_clock::now();
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, cand_left);
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], c.trc, cand_right);
        cand_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - u0).count());
      }
      if (base_left.bins != cand_left.bins || base_right.bins != cand_right.bins || base_left.valid_total != cand_left.valid_total || base_right.valid_total != cand_right.valid_total) {
        return fail("benchmark paths disagree on bins");
      }
      const auto spread = [](const std::vector<int64_t>& samples) {
        const auto mm = std::minmax_element(samples.begin(), samples.end());
        return std::to_string(*mm.second - *mm.first);
      };
      const int64_t base_median = median_us(base_us);
      const int64_t cand_median = median_us(cand_us);
      std::cout << size[0] << "x" << size[1] << " " << c.label << " serial_median_us=" << base_median << " serial_spread_us=" << spread(base_us) << " parallel_median_us=" << cand_median
                << " parallel_spread_us=" << spread(cand_us) << " speedup_x=";
      if (cand_median > 0) {
        std::cout << (static_cast<double>(base_median) / static_cast<double>(cand_median));
      } else {
        std::cout << "n/a";
      }
      std::cout << "\n";
    }
  }
  return EXIT_SUCCESS;
}

struct LoadGuard {
  std::atomic<bool> run{true};
  std::atomic<uint64_t> sink{0};
  std::vector<std::thread> threads;

  explicit LoadGuard(const int thread_count, std::vector<uint16_t>& buffer) {
    threads.reserve(static_cast<size_t>(thread_count));
    for (int i = 0; i < thread_count; ++i) {
      threads.emplace_back([this, &buffer, i]() {
        uint64_t local = static_cast<uint64_t>(i);
        while (run.load(std::memory_order_relaxed)) {
          for (size_t n = static_cast<size_t>(i) & 15U; n < buffer.size(); n += 16) {
            local += buffer[n];
          }
        }
        sink.fetch_add(local, std::memory_order_relaxed);
      });
    }
  }

  ~LoadGuard() {
    run.store(false, std::memory_order_relaxed);
    for (auto& thread : threads) {
      if (thread.joinable()) {
        thread.join();
      }
    }
  }
};

int64_t time_two_pane_us(FrameHolder& left, FrameHolder& right, const hdr_luminance_waveform::WaveformHorizon& horizon, const AVColorTransferCharacteristic trc, const bool serial) {
  hdr_luminance_histogram::PaneHistogram a;
  hdr_luminance_histogram::PaneHistogram b;
  const auto t0 = std::chrono::steady_clock::now();
  if (serial) {
    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, left.frame->width, left.frame->height, trc, a);
    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, right.frame->width, right.frame->height, trc, b);
  } else {
    hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, left.frame->width, left.frame->height, trc, a);
    hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, right.frame->width, right.frame->height, trc, b);
  }
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
}

int run_contention() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  constexpr int kWarmup = 2;
  constexpr int kTimed = 5;
  constexpr int kWidth = 3840;
  constexpr int kHeight = 2160;
  FrameHolder left(kWidth, kHeight, AVCOL_TRC_SMPTE2084);
  FrameHolder right(kWidth, kHeight, AVCOL_TRC_SMPTE2084);
  fill_pattern(left, 1);
  fill_pattern(right, 2);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
  hdr_luminance_histogram::PaneHistogram serial_left;
  hdr_luminance_histogram::PaneHistogram parallel_left;
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, AVCOL_TRC_SMPTE2084, serial_left);
  hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, AVCOL_TRC_SMPTE2084, parallel_left);
  if (!pane_histograms_equal(serial_left, parallel_left)) {
    return fail("contention paths disagree before timing");
  }
  const unsigned hc = std::thread::hardware_concurrency();
  const int half = (hc == 0U) ? 4 : std::max(1, static_cast<int>(hc / 2));
  std::vector<uint16_t> traffic(static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight));
  for (size_t i = 0; i < traffic.size(); i += 64) {
    traffic[i] = static_cast<uint16_t>(i);
  }
  const auto sample = [&](const bool serial, LoadGuard* load) {
    (void)load;
    std::vector<int64_t> samples;
    samples.reserve(kTimed);
    for (int i = 0; i < kWarmup; ++i) {
      time_two_pane_us(left, right, horizon, AVCOL_TRC_SMPTE2084, serial);
    }
    for (int i = 0; i < kTimed; ++i) {
      samples.push_back(time_two_pane_us(left, right, horizon, AVCOL_TRC_SMPTE2084, serial));
    }
    return samples;
  };
  const auto spread_of = [](const std::vector<int64_t>& samples) {
    const auto mm = std::minmax_element(samples.begin(), samples.end());
    return *mm.second - *mm.first;
  };
  auto idle_parallel = sample(false, nullptr);
  auto idle_serial = sample(true, nullptr);
  std::vector<int64_t> half_parallel;
  std::vector<int64_t> half_serial;
  std::vector<int64_t> full_parallel;
  std::vector<int64_t> full_serial;
  {
    LoadGuard load(half, traffic);
    half_parallel = sample(false, &load);
    half_serial = sample(true, &load);
  }
  {
    LoadGuard load(static_cast<int>(std::max(1U, hc)), traffic);
    full_parallel = sample(false, nullptr);
    full_serial = sample(true, nullptr);
  }
  std::cout << "HDR histogram CPU contention (two 3840x2160 PQ panes, shipping optimized policy)\n";
  std::cout << "background=streaming scan of a second 4K RGB48-sized buffer; warmup=" << kWarmup << " timed=" << kTimed << " hc=" << hc << "\n";
  std::cout << "idle_parallel_median_us=" << median_us(idle_parallel) << " idle_parallel_spread_us=" << spread_of(idle_parallel) << "\n";
  std::cout << "idle_serial_median_us=" << median_us(idle_serial) << " idle_serial_spread_us=" << spread_of(idle_serial) << "\n";
  std::cout << "half_load_threads=" << half << " parallel_median_us=" << median_us(half_parallel) << " parallel_spread_us=" << spread_of(half_parallel)
            << " serial_median_us=" << median_us(half_serial) << " serial_spread_us=" << spread_of(half_serial) << "\n";
  std::cout << "full_load_threads=" << std::max(1U, hc) << " parallel_median_us=" << median_us(full_parallel) << " parallel_spread_us=" << spread_of(full_parallel)
            << " serial_median_us=" << median_us(full_serial) << " serial_spread_us=" << spread_of(full_serial) << "\n";
  if (median_us(half_parallel) > median_us(half_serial) && median_us(half_serial) > 0) {
    std::cout << "note=shipping parallel path slower than serial under half-machine load\n";
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(const int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "--benchmark") {
    return run_benchmark();
  }
  if (argc > 1 && std::string(argv[1]) == "--contention") {
    return run_contention();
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
  if (test_parallel_matches_serial_row_scan() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_parallel_stale_counts() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_parallel_invalid_and_padded_inputs() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_production_policy_dispatches_above_cutoff() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  std::cout << "test_hdr_luminance_histogram: OK\n";
  return EXIT_SUCCESS;
}