#include <algorithm>
#include <array>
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
#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_luminance_waveform.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "row_workers.h"
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
extern "C" {
#include <libavutil/imgutils.h>
}

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

// ExitProcess waits on the loader lock, so a MinGW TLS join deadlock would swallow std::_Exit.
[[noreturn]] void exit_hung_submitters(const char* msg) {
  std::cerr << "FAIL: " << msg << "\n";

#if defined(_WIN32)
  TerminateProcess(GetCurrentProcess(), static_cast<UINT>(EXIT_FAILURE));
#endif

  std::_Exit(EXIT_FAILURE);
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

  return hdr_color::HlgReference{}.luminance_nits(y_scene);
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

    if (i > 0 && mins[i] <= mins[i - 1] * (1.0F + 1.0F / 32)) {
      return fail("adjacent PQ edges must not fit in the same lookup bucket");
    }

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

  for (float nits : {-1.0F, -0.0F, 0.0F}) {
    if (hdr_luminance_histogram::bin_index_for_display_nits(nits) != 0) {
      return fail("black bin");
    }
  }

  // Check both ends of each coarse lookup bucket against the sorted thresholds.
  for (int exponent = -20; exponent <= 14; ++exponent) {
    for (int fraction = 32; fraction < 64; ++fraction) {
      const float first = std::ldexp(static_cast<float>(fraction), exponent - 5);
      const float last = std::nextafter(std::ldexp(static_cast<float>(fraction + 1), exponent - 5), 0.0F);

      for (float nits : {first, last}) {
        const int expected = static_cast<int>(std::upper_bound(mins.begin(), mins.end(), nits) - mins.begin()) - 1;

        if (hdr_luminance_histogram::bin_index_for_display_nits(nits) != expected) {
          return fail("lookup bucket must agree with exact threshold search");
        }
      }
    }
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

int test_visible_range() {
  using namespace hdr_luminance_histogram;

  // 999 and 1001 nits share a PQ bin. Cutting by bin number would lose one
  // side of this boundary or mislabel the in-range portion of the bin.
  const int bin = bin_index_for_display_nits(999.0F);
  if (bin != bin_index_for_display_nits(1001.0F)) {
    return fail("expected a shared PQ bin across the limit");
  }

  for (int size : {8, 512}) {
    FrameHolder left(size, size, AVCOL_TRC_SMPTE2084);
    FrameHolder right(size, size, AVCOL_TRC_SMPTE2084);

    left.fill_neutral_pq(999);
    right.fill_neutral_pq(1001);

    for (int y = 0; y < size; ++y) {
      auto* row = reinterpret_cast<uint16_t*>(right.frame->data[0] + y * right.frame->linesize[0]);
      std::fill_n(row, 3 * size / 2, pq_sample(999));
    }

    hdr_scope_job::NativeHdrWaveformJob job;
    job.roi_w = job.roi_h = size;
    job.left_content_w = job.left_content_h = job.right_content_w = job.right_content_h = size;
    job.options.histogram.max_nits = 1000;

    hdr_scope_job::NativeHdrHistogramResult result;
    if (!hdr_scope_job::fill_frame_refs(job, left.frame, right.frame) || !hdr_scope_job::rasterize_native_hdr_histogram(job, result)) {
      return fail("histogram range job");
    }

    const auto& data = result.histograms.front();
    const auto total = static_cast<uint64_t>(size * size);

    if (data.left.valid_total != total || data.right.valid_total != total || data.left.above_range || data.left.bins[bin] != total || data.right.above_range != total / 2 || data.right.bins[bin] != total / 2 ||
        percent_of_valid(data.right.bins[bin], data.right.valid_total) != 50) {
      return fail("histogram range must retain all samples in its percentage denominator");
    }

    job.options.histogram.max_nits = 10000;

    if (!hdr_scope_job::rasterize_native_hdr_histogram(job, result) || result.histograms.front().right.above_range || result.histograms.front().right.bins[bin] != total) {
      return fail("full histogram after a limited range");
    }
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

    const auto photo = hdr_color::hdr_rgb48_pixel_photometry(c.sample, c.sample, c.sample, c.trc, {}, c.primaries);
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

void fill_colored_sdr(FrameHolder& frame, const int bias_r, const int bias_g, const int bias_b, const uint16_t probe_r, const uint16_t probe_g, const uint16_t probe_b) {
  for (int y = 0; y < frame.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);

    for (int x = 0; x < frame.frame->width; ++x) {
      row[x * 3 + 0] = static_cast<uint16_t>((x * 40 + y * 90 + bias_r) % 65535);
      row[x * 3 + 1] = static_cast<uint16_t>((x * 70 + y * 15 + bias_g) % 65535);
      row[x * 3 + 2] = static_cast<uint16_t>((x * 11 + y * 130 + bias_b) % 65535);

      if ((x + y) % 17 == 0) {
        row[x * 3 + 0] = 0;
        row[x * 3 + 1] = 0;
        row[x * 3 + 2] = 0;
      }
    }
  }

  uint16_t* probe = reinterpret_cast<uint16_t*>(frame.frame->data[0] + 2 * frame.frame->linesize[0]);
  probe[1 * 3 + 0] = probe_r;
  probe[1 * 3 + 1] = probe_g;
  probe[1 * 3 + 2] = probe_b;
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
      {AVCOL_TRC_SMPTE2084,
       AVCOL_PRI_BT2020,
       [](FrameHolder& f) {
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
      {AVCOL_TRC_ARIB_STD_B67,
       AVCOL_PRI_BT2020,
       [](FrameHolder& f) {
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
      {AVCOL_TRC_BT709, AVCOL_PRI_BT709, [](FrameHolder& f) { fill_colored_sdr(f, 18000, 6000, 22000, 48000, 9000, 3000); }},
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709, [](FrameHolder& f) { fill_colored_sdr(f, 4000, 12000, 28000, 48000, 9000, 3000); }},
      {AVCOL_TRC_SMPTE170M, AVCOL_PRI_SMPTE170M, [](FrameHolder& f) { fill_colored_sdr(f, 30000, 4000, 9000, 52000, 7000, 16000); }},
      {AVCOL_TRC_GAMMA28, AVCOL_PRI_BT470BG, [](FrameHolder& f) { fill_colored_sdr(f, 2000, 26000, 14000, 4000, 45000, 20000); }},
  };

  std::vector<hdr_luminance_histogram::PaneHistogram> sdr_serials;

  for (const auto& tc : transfers) {
    FrameHolder frame(17, 13, tc.trc, tc.primaries);
    tc.fill(frame);

    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(17, 13, 1, 2, 15, 11);
    hdr_luminance_histogram::PaneHistogram serial;

    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, tc.trc, serial);

    if (frame.frame->linesize[0] <= 17 * static_cast<int>(sizeof(uint16_t)) * 3) {
      return fail("fixture must use a padded row pitch");
    }

    const float white = hdr_color::is_sdr_comparison_transfer(tc.trc) ? 203.0F : hdr_color::kDefaultSdrWhiteNits;
    hdr_luminance_histogram::PaneHistogram serial_white;

    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, tc.trc, serial_white, {white});

    if (hdr_color::is_sdr_comparison_transfer(tc.trc)) {
      sdr_serials.push_back(serial_white);
    }

    for (const int workers : worker_counts) {
      hdr_luminance_histogram::PaneHistogram parallel;
      hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, tc.trc, parallel, workers, {white});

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

  if (sdr_serials.size() != 4) {
    return fail("forced dispatch must cover BT.709, sRGB, SMPTE170M and gamma 2.8");
  }

  for (size_t i = 0; i < sdr_serials.size(); ++i) {
    for (size_t j = i + 1; j < sdr_serials.size(); ++j) {
      if (pane_histograms_equal(sdr_serials[i], sdr_serials[j])) {
        return fail("SDR decoding and primary paths must not collapse to the same bins");
      }
    }
  }

  const struct Probe {
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
    uint16_t r;
    uint16_t g;
    uint16_t b;
  } probes[] = {
      {AVCOL_TRC_BT709, AVCOL_PRI_BT709, 48000, 9000, 3000},
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709, 48000, 9000, 3000},
      {AVCOL_TRC_SMPTE170M, AVCOL_PRI_SMPTE170M, 52000, 7000, 16000},
      {AVCOL_TRC_GAMMA28, AVCOL_PRI_BT470BG, 4000, 45000, 20000},
  };

  int probe_bins[4] = {};

  for (int i = 0; i < 4; ++i) {
    const auto photo = hdr_color::hdr_rgb48_pixel_photometry(probes[i].r, probes[i].g, probes[i].b, probes[i].trc, {203.0F}, probes[i].primaries);
    if (!photo.valid) {
      return fail("SDR probe photometry");
    }

    probe_bins[i] = hdr_luminance_histogram::bin_index_for_display_nits(photo.y_bt2020_nits);
  }

  if (probe_bins[0] == probe_bins[1] || probe_bins[2] == probe_bins[3] || probe_bins[0] == probe_bins[2]) {
    return fail("probe samples must separate BT.709 from sRGB and PAL gamma 2.8 from NTSC SMPTE170M");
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
  hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*right.frame, mixed_horizon, ConversionFit::Stretch, 9, 5, AVCOL_TRC_BT709, right_serial, {203.0F});
  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*left.frame, mixed_horizon, ConversionFit::Stretch, 9, 5, AVCOL_TRC_SMPTE2084, left_parallel, 4);

  if (!pane_histograms_equal(left_serial, left_parallel) || !dispatch_slots_are(4)) {
    return fail("mixed left PQ pane must dispatch");
  }

  hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*right.frame, mixed_horizon, ConversionFit::Stretch, 9, 5, AVCOL_TRC_BT709, right_parallel, 4, {203.0F});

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

  const hdr_luminance_waveform::WaveformHorizon oversized{-3, -2, 40, 35, true};

  for (auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_BT709}) {
    hdr_luminance_histogram::PaneHistogram expected;
    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*frame.frame, horizon, ConversionFit::Stretch, 32, 32, trc, expected);
    hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*frame.frame, oversized, ConversionFit::Stretch, 32, 32, trc, clipped, 4);

    if (clipped.valid_total != 32 * 32 || !pane_histograms_equal(expected, clipped)) {
      return fail("clip custom horizons to the frame before row dispatch");
    }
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

  hdr_scope_job::NativeHdrWaveformJob job;
  job.epoch = 1;
  job.submit_seq = 1;

  job.roi_x = 0;
  job.roi_y = 0;
  job.roi_w = kWidth;
  job.roi_h = kHeight;
  job.fit = ConversionFit::Stretch;

  job.left_content_w = kWidth;
  job.left_content_h = kHeight;
  job.right_content_w = kWidth;
  job.right_content_h = kHeight;

  job.pane_width = 512;
  job.pane_height = 256;
  job.output_mask = hdr_scope_job::kNativeHdrOutputHistogram;

  if (!hdr_scope_job::fill_frame_refs(job, frame.frame, frame.frame)) {
    return fail("scope job must retain the parallel-sized frames");
  }

  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);

  if (!completed.histogram.ok || completed.histogram.histograms.empty() || !pane_histograms_equal(serial, completed.histogram.histograms.front().left) || !pane_histograms_equal(serial, completed.histogram.histograms.front().right) ||
      !dispatch_slots_are(expect_slots)) {
    return fail("histogram scope job on a 512x512 ROI must match the serial scan and dispatch");
  }

  return EXIT_SUCCESS;
}

int test_dispatch_slots_stay_with_submitter() {
  hdr_color::ensure_pq_rgb48_lut_initialized();

  FrameHolder two_rows(32, 8, AVCOL_TRC_SMPTE2084);
  FrameHolder four_rows(32, 8, AVCOL_TRC_SMPTE2084);

  fill_pattern(two_rows, 11);
  fill_pattern(four_rows, 12);

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(32, 8, 0, 0, 32, 8);
  std::atomic<int> phase{0};

  const auto arrive = [&phase](const int target) {
    phase.fetch_add(1, std::memory_order_acq_rel);

    while (phase.load(std::memory_order_acquire) < target) {
      std::this_thread::yield();
    }
  };

  std::array<uint8_t, 4> two_marks{};
  std::array<uint8_t, 4> four_marks{};
  int two_ok = 0;
  int four_ok = 0;
  std::atomic<int> finished{0};

  std::thread two([&]() {
    struct ReleasePool {
      std::atomic<int>& finished;

      ~ReleasePool() {
        hdr_luminance_histogram::release_histogram_row_workers();
        finished.fetch_add(1, std::memory_order_release);
      }
    } release_pool{finished};

    arrive(2);

    hdr_luminance_histogram::PaneHistogram parallel;
    hdr_luminance_histogram::PaneHistogram serial;

    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*two_rows.frame, horizon, ConversionFit::Stretch, 32, 8, AVCOL_TRC_SMPTE2084, serial);
    hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*two_rows.frame, horizon, ConversionFit::Stretch, 32, 8, AVCOL_TRC_SMPTE2084, parallel, 2);

    two_ok = pane_histograms_equal(serial, parallel) ? 1 : 0;
    arrive(4);

    two_marks = hdr_luminance_histogram::last_histogram_dispatch_slots();
  });

  std::thread four([&]() {
    struct ReleasePool {
      std::atomic<int>& finished;

      ~ReleasePool() {
        hdr_luminance_histogram::release_histogram_row_workers();
        finished.fetch_add(1, std::memory_order_release);
      }
    } release_pool{finished};

    arrive(2);

    hdr_luminance_histogram::PaneHistogram parallel;
    hdr_luminance_histogram::PaneHistogram serial;

    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*four_rows.frame, horizon, ConversionFit::Stretch, 32, 8, AVCOL_TRC_SMPTE2084, serial);
    hdr_luminance_histogram::accumulate_pane_histogram_with_row_workers(*four_rows.frame, horizon, ConversionFit::Stretch, 32, 8, AVCOL_TRC_SMPTE2084, parallel, 4);

    four_ok = pane_histograms_equal(serial, parallel) ? 1 : 0;
    arrive(4);

    four_marks = hdr_luminance_histogram::last_histogram_dispatch_slots();
  });

  std::atomic<bool> submitters_joined{false};

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);

  std::thread join_watchdog([&]() {
    while (!submitters_joined.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    if (!submitters_joined.load(std::memory_order_acquire)) {
      exit_hung_submitters("histogram submitter threads did not exit before the join deadline");
    }
  });

  while (finished.load(std::memory_order_acquire) < 2 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  if (finished.load(std::memory_order_acquire) < 2) {
    exit_hung_submitters("histogram submitter threads did not release RowWorkers before the join deadline");
  }

  two.join();
  four.join();
  submitters_joined.store(true, std::memory_order_release);
  join_watchdog.join();

  const auto marks_are = [](const std::array<uint8_t, 4>& marks, const int active) {
    for (int i = 0; i < 4; ++i) {
      if (marks[static_cast<size_t>(i)] != (i < active ? 1 : 0)) {
        return false;
      }
    }

    return true;
  };

  if (two_ok == 0 || four_ok == 0 || !marks_are(two_marks, 2) || !marks_are(four_marks, 4)) {
    return fail("each submitter must keep its own dispatch marks after both scans finish");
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

int64_t percentile_us(std::vector<int64_t> samples, const double fraction) {
  if (samples.empty()) {
    return 0;
  }

  std::sort(samples.begin(), samples.end());
  const size_t rank = static_cast<size_t>(std::ceil(fraction * static_cast<double>(samples.size())));

  const size_t index = std::min(samples.size() - 1, rank == 0 ? 0 : rank - 1);

  return samples[index];
}

int64_t spread_us(const std::vector<int64_t>& samples) {
  if (samples.empty()) {
    return 0;
  }

  const auto mm = std::minmax_element(samples.begin(), samples.end());

  return *mm.second - *mm.first;
}

uint16_t encode_hlg_scene(const float scene) {
  constexpr float kA = 0.17883277F;
  constexpr float kB = 0.28466892F;
  constexpr float kC = 0.55991073F;

  const float linear = std::min(1.0F, std::max(0.0F, scene));
  const float signal = (linear <= (1.0F / 12.0F)) ? std::sqrt(3.0F * linear) : (kA * std::log(12.0F * linear - kB) + kC);

  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, signal)) * 65535.0F));
}

uint16_t encode_bt709_linear(const float linear) {
  const float signal = std::pow(std::min(1.0F, std::max(0.0F, linear)), 1.0F / 2.4F);

  return static_cast<uint16_t>(std::lround(signal * 65535.0F));
}

uint16_t encode_scene_channel(const AVColorTransferCharacteristic trc, const float relative) {
  const float clamped = std::min(1.0F, std::max(0.0F, relative));

  if (trc == AVCOL_TRC_SMPTE2084) {
    return pq_sample(std::pow(clamped, 2.2F) * 4000.0F);
  }
  if (trc == AVCOL_TRC_ARIB_STD_B67) {
    return encode_hlg_scene(clamped);
  }

  return encode_bt709_linear(clamped);
}

void fill_encoded_scene(FrameHolder& frame, const int seed) {
  const int width = frame.frame->width;
  const int height = frame.frame->height;

  const AVColorTransferCharacteristic trc = frame.frame->color_trc;

  for (int y = 0; y < height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    const float fy = (static_cast<float>(y) + static_cast<float>(seed * 13)) / static_cast<float>(std::max(1, height));
    const int band = (y * 5) / std::max(1, height);

    const float shade = band == 0 ? 0.04F : (band == 1 ? 0.22F : (band == 2 ? 0.55F : (band == 3 ? 0.90F : 1.0F)));

    for (int x = 0; x < width; ++x) {
      const float fx = static_cast<float>((x * 3 + seed * 97) % std::max(1, width)) / static_cast<float>(std::max(1, width));

      float r = shade * (0.35F + 0.65F * fx);
      float g = shade * (0.20F + 0.80F * (1.0F - fx));
      float b = shade * (0.15F + 0.85F * fy);

      if (band >= 4) {
        const int stripe = x % 32;
        const float peak = stripe < 4 ? 0.0F : (stripe >= 28 ? 1.0F : shade);

        r = g = b = peak;

        if (trc == AVCOL_TRC_SMPTE2084 && stripe >= 28) {
          row[x * 3 + 0] = pq_sample(10000.0F);
          row[x * 3 + 1] = pq_sample(10000.0F);
          row[x * 3 + 2] = pq_sample(10000.0F);
          continue;
        }
      }

      row[x * 3 + 0] = encode_scene_channel(trc, r);
      row[x * 3 + 1] = encode_scene_channel(trc, g);
      row[x * 3 + 2] = encode_scene_channel(trc, b);
    }
  }
}

int production_dispatch_slots(const int rows, const int width) {
  if (rows < 128 || width <= 0) {
    return 0;
  }
  if (static_cast<long long>(rows) * static_cast<long long>(width) < 512LL * 512LL) {
    return 0;
  }

  const unsigned hc = std::thread::hardware_concurrency();
  if (hc == 0U) {
    return 0;
  }

  const int budget = std::min(4, static_cast<int>(hc / 2));
  if (budget < 2) {
    return 0;
  }

  return std::min(budget, rows);
}

int run_benchmark() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();

  struct Case {
    const char* label;
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
  };

  const Case cases[]{
      {"PQ", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020},
      {"HLG", AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020},
      {"SDR", AVCOL_TRC_BT709, AVCOL_PRI_BT709},
  };
  const int sizes[][2]{{1920, 1080}, {3840, 2160}};

  constexpr int kWarmup = 2;
  constexpr int kTimed = 5;

  std::cout << "HDR histogram CPU benchmark (both panes, full-frame ROI)\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";
  std::cout << "baseline=accumulate_pane_histogram_serial_row_scan candidate=accumulate_pane_histogram_optimized\n";
  std::cout << "scene=five horizontal bands (shadow, midtone, highlight, peak, black/peak stripes), unbalanced RGB, left seed=1 right seed=2\n";
  std::cout << "encode=PQ pow(relative,2.2)*4000 nits with stripe at 10000; HLG BT.2100 inverse OETF; BT.709 inverse gamma 2.4 at the default 100-nit white\n";

  for (const auto& size : sizes) {
    for (const auto& c : cases) {
      FrameHolder left(size[0], size[1], c.trc, c.primaries);
      FrameHolder right(size[0], size[1], c.trc, c.primaries);

      fill_encoded_scene(left, 1);
      fill_encoded_scene(right, 2);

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

      if (base_left.bins != cand_left.bins || base_right.bins != cand_right.bins || base_left.valid_total != cand_left.valid_total || base_right.valid_total != cand_right.valid_total || base_left.valid_total == 0 ||
          pane_histograms_equal(base_left, base_right)) {
        return fail("benchmark paths disagree on bins or panes are not distinct");
      }

      const int64_t base_median = median_us(base_us);
      const int64_t cand_median = median_us(cand_us);

      std::cout << size[0] << "x" << size[1] << " " << c.label << " serial_median_us=" << base_median << " serial_spread_us=" << spread_us(base_us) << " parallel_median_us=" << cand_median << " parallel_spread_us=" << spread_us(cand_us)
                << " speedup_x=";

      if (cand_median > 0) {
        std::cout << (static_cast<double>(base_median) / static_cast<double>(cand_median));
      } else {
        std::cout << "n/a";
      }

      if (cand_median >= base_median && base_median > 0) {
        std::cout << " note=parallel_not_faster";
      }

      std::cout << "\n";
    }
  }

  FrameHolder cutoff(3840, 2160, AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020);
  fill_encoded_scene(cutoff, 3);

  const struct Cutoff {
    const char* label;
    int rows;
    int width;
  } cutoffs[]{
      {"below_row_cutoff", 127, 3840},
      {"below_pixel_cutoff", 128, 2047},
      {"at_pixel_cutoff", 128, 2048},
  };

  for (const auto& cut : cutoffs) {
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(3840, 2160, 0, 0, cut.width, cut.rows);
    hdr_luminance_histogram::PaneHistogram serial;
    hdr_luminance_histogram::PaneHistogram policy;

    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*cutoff.frame, horizon, ConversionFit::Stretch, 3840, 2160, AVCOL_TRC_SMPTE2084, serial);
    hdr_luminance_histogram::accumulate_pane_histogram_optimized(*cutoff.frame, horizon, ConversionFit::Stretch, 3840, 2160, AVCOL_TRC_SMPTE2084, policy);

    const int expect = production_dispatch_slots(cut.rows, cut.width);
    if (!pane_histograms_equal(serial, policy) || !dispatch_slots_are(expect)) {
      return fail(std::string("cutoff policy mismatch for ") + cut.label);
    }

    std::cout << "cutoff " << cut.label << " roi=" << cut.width << "x" << cut.rows << " slots=" << expect << " serial_fallback=" << (expect == 0 ? 1 : 0) << "\n";
  }

  return EXIT_SUCCESS;
}

struct ContentionWindow {
  int64_t elapsed_us{0};
  int64_t staging_pairs{0};
  int64_t staging_p95_us{0};
  int scope_jobs{0};
  int64_t histogram_median_us{0};
  int64_t histogram_spread_us{0};
};

ContentionWindow measure_contention_window(
    FrameHolder& left,
    FrameHolder& right,
    const AVColorTransferCharacteristic trc,
    const bool serial,
    const bool with_waveform,
    RowWorkers& upload_pool,
    hdr_native_fp16_upload::StagingBuffer& staging,
    hdr_color::SdrUploadLut& sdr_lut) {
  constexpr int kWidth = 3840;
  constexpr int kHeight = 2160;
  constexpr int kPaneW = 512;
  constexpr int kPaneH = 256;
  constexpr int kWindowMs = 3000;
  constexpr int64_t kIntervalUs = 250000;

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.scrgb_content_white_nits = hdr_color::platform_scrgb_content_white_nits();
  ctx.sdr_lut = &sdr_lut;
  ctx.row_workers = &upload_pool;

  const SDL_Rect roi{0, 0, kWidth, kHeight};
  std::atomic<uint64_t> sink{0};

  struct StageSample {
    int64_t elapsed_us{0};
    std::chrono::steady_clock::time_point begin{};
    std::chrono::steady_clock::time_point end{};
  };

  const auto stage_pair = [&]() {
    StageSample sample;
    sample.begin = std::chrono::steady_clock::now();

    const auto left_view = hdr_native_fp16_upload::stage_region(staging, kWidth, kHeight, *left.frame, roi, false, ctx);
    const auto right_view = hdr_native_fp16_upload::stage_region(staging, kWidth, kHeight, *right.frame, roi, false, ctx);

    if (left_view.upload_pixels != nullptr) {
      sink.fetch_add(left_view.upload_pixels[0], std::memory_order_relaxed);
    }

    if (right_view.upload_pixels != nullptr) {
      sink.fetch_add(right_view.upload_pixels[0], std::memory_order_relaxed);
    }

    sample.end = std::chrono::steady_clock::now();
    sample.elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(sample.end - sample.begin).count();

    return sample;
  };

  const auto scope_job = [&](int64_t& histogram_us) {
    std::vector<uint8_t> rgb;
    hdr_luminance_waveform::HstackLayout layout;
    std::array<hdr_luminance_waveform::PaneStats, 2> stats;

    if (with_waveform) {
      hdr_luminance_waveform::build_hstack_waveform_bitmap(*left.frame, *right.frame, ConversionFit::Stretch, kWidth, kHeight, kWidth, kHeight, 0, 0, kWidth, kHeight, kPaneW, kPaneH, rgb, layout, stats);

      if (!rgb.empty()) {
        sink.fetch_add(rgb.back(), std::memory_order_relaxed);
      }
    }

    hdr_luminance_histogram::PaneHistogram a;
    hdr_luminance_histogram::PaneHistogram b;

    const auto t0 = std::chrono::steady_clock::now();

    if (serial) {
      hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, a);
      hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, b);
    } else {
      hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, a);
      hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, b);
    }

    histogram_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    sink.fetch_add(a.valid_total + b.valid_total, std::memory_order_relaxed);
  };

  stage_pair();

  int64_t warmup_histogram_us = 0;
  scope_job(warmup_histogram_us);

  std::atomic<bool> run{true};
  std::vector<int64_t> pair_us;
  std::vector<int64_t> histogram_us;

  std::chrono::steady_clock::time_point staging_begin{};
  std::chrono::steady_clock::time_point staging_end{};

  std::thread staging_thread([&]() {
    while (run.load(std::memory_order_relaxed)) {
      const StageSample sample = stage_pair();

      if (pair_us.empty()) {
        staging_begin = sample.begin;
      }

      staging_end = sample.end;
      pair_us.push_back(sample.elapsed_us);
    }
  });

  std::thread scope_thread([&]() {
    struct ReleasePools {
      ~ReleasePools() {
        hdr_luminance_histogram::release_histogram_row_workers();
        hdr_luminance_waveform::release_waveform_row_workers();
      }
    } release_pools;

    auto next = std::chrono::steady_clock::now();

    while (run.load(std::memory_order_relaxed)) {
      const auto now = std::chrono::steady_clock::now();

      if (now < next) {
        std::this_thread::sleep_until(next);
      }

      if (!run.load(std::memory_order_relaxed)) {
        break;
      }

      next += std::chrono::microseconds(kIntervalUs);

      int64_t sample = 0;
      scope_job(sample);
      histogram_us.push_back(sample);
    }
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(kWindowMs));
  run.store(false, std::memory_order_relaxed);
  staging_thread.join();
  scope_thread.join();

  ContentionWindow window;

  // pairs/s uses the same interval that counted staging pairs: first counted pair through the last, including the in-flight pair after the stop flag. Scope-thread join and pool release stay outside this interval.
  if (!pair_us.empty()) {
    window.elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(staging_end - staging_begin).count();
  }

  window.staging_pairs = static_cast<int64_t>(pair_us.size());
  window.staging_p95_us = percentile_us(pair_us, 0.95);
  window.scope_jobs = static_cast<int>(histogram_us.size());
  window.histogram_median_us = median_us(histogram_us);
  window.histogram_spread_us = spread_us(histogram_us);
  (void)sink;

  return window;
}

int run_contention() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();

  constexpr int kWidth = 3840;
  constexpr int kHeight = 2160;

  struct Case {
    const char* label;
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
  };

  const Case cases[]{
      {"PQ", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020},
      {"HLG", AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020},
      {"SDR", AVCOL_TRC_BT709, AVCOL_PRI_BT709},
  };

  const struct Mode {
    const char* label;
    bool waveform;
  } modes[]{{"F1", false}, {"F1+F3", true}};

  RowWorkers upload_pool;
  hdr_color::SdrUploadLut sdr_lut;

  std::cout << "HDR histogram playback contention (two 3840x2160 panes)\n";
  std::cout << "upload=stage_region full-frame scRGB, one warmed buffer, display-equivalent RowWorkers size=" << upload_pool.size() << "\n";
  std::cout << "scope=512x256 panes, waveform then histogram when F1+F3, submit interval 250 ms, window 3000 ms, repeats=2 alternating serial then parallel\n";
  std::cout << "pairs/s elapsed=first counted staging pair through last counted pair, excluding scope-thread shutdown\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";

  for (const auto& c : cases) {
    FrameHolder left(kWidth, kHeight, c.trc, c.primaries);
    FrameHolder right(kWidth, kHeight, c.trc, c.primaries);

    fill_encoded_scene(left, 1);
    fill_encoded_scene(right, 2);

    sdr_lut.select(c.trc, c.primaries, hdr_color::platform_scrgb_content_white_nits(), hdr_color::kDefaultSdrWhiteNits);

    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);

    hdr_luminance_histogram::PaneHistogram serial_left;
    hdr_luminance_histogram::PaneHistogram serial_right;

    hdr_luminance_histogram::PaneHistogram parallel_left;
    hdr_luminance_histogram::PaneHistogram parallel_right;

    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, c.trc, serial_left);
    hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, c.trc, serial_right);
    hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, c.trc, parallel_left);
    hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, c.trc, parallel_right);

    if (!pane_histograms_equal(serial_left, parallel_left) || !pane_histograms_equal(serial_right, parallel_right)) {
      return fail(std::string("contention paths disagree before timing for ") + c.label);
    }

    hdr_native_fp16_upload::StagingBuffer staging;

    for (const auto& mode : modes) {
      for (int repeat = 0; repeat < 2; ++repeat) {
        for (const bool serial : {true, false}) {
          const ContentionWindow window = measure_contention_window(left, right, c.trc, serial, mode.waveform, upload_pool, staging, sdr_lut);
          const double seconds = static_cast<double>(window.elapsed_us) / 1000000.0;

          const double pairs_per_s = seconds > 0.0 ? static_cast<double>(window.staging_pairs) / seconds : 0.0;

          std::cout << c.label << " " << mode.label << " repeat=" << repeat << " histogram=" << (serial ? "serial" : "parallel") << " elapsed_us=" << window.elapsed_us << " staging_pairs=" << window.staging_pairs
                    << " pairs_per_s=" << pairs_per_s << " staging_p95_us=" << window.staging_p95_us << " scope_jobs=" << window.scope_jobs << " histogram_median_us=" << window.histogram_median_us
                    << " histogram_spread_us=" << window.histogram_spread_us << "\n";
        }
      }
    }
  }

  return EXIT_SUCCESS;
}

}  // namespace

int main(const int argc, char** argv) {
  struct ReleaseHistogramWorkers {
    ~ReleaseHistogramWorkers() { hdr_luminance_histogram::release_histogram_row_workers(); }
  } release_histogram_workers;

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
  if (test_visible_range() != EXIT_SUCCESS) {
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
  if (test_dispatch_slots_stay_with_submitter() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_luminance_histogram: OK\n";
  return EXIT_SUCCESS;
}
