#include "hdr_luminance_histogram.h"
#include "hdr_color.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_metadata.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>

namespace hdr_luminance_histogram {

std::array<uint8_t, 4>& histogram_dispatch_slots();

namespace {

using namespace hdr_luminance_waveform;

using SampleBounds = hdr_luminance_scope_row::SampleBounds;

// ST 2084 inverse at exact rational PQ code i/256; float pq_signal_to_linear_nits is not accurate enough for bin edges.
long double pq_bin_code_to_nits(const int bin_index) {
  constexpr long double kPqM1 = 2610.0L / 16384.0L;
  constexpr long double kPqM2 = 2523.0L / 32.0L;
  constexpr long double kPqC1 = 3424.0L / 4096.0L;
  constexpr long double kPqC2 = 2413.0L / 128.0L;
  constexpr long double kPqC3 = 2392.0L / 128.0L;
  constexpr long double kPqMaxNits = 10000.0L;
  const long double pq = std::max(0.0L, static_cast<long double>(bin_index) / static_cast<long double>(kBinCount));
  const long double pm = std::pow(pq, 1.0L / kPqM2);
  const long double num = std::max(pm - kPqC1, 0.0L);
  const long double den = kPqC2 - kPqC3 * pm;
  return (den > 0.0L) ? (kPqMaxNits * std::pow(num / den, 1.0L / kPqM1)) : 0.0L;
}

float first_float_at_or_above_nits(const long double exact_nits) {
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

std::array<float, kBinCount> build_bin_min_nits() {
  std::array<float, kBinCount> table{};
  for (int i = 0; i < kBinCount; ++i) {
    table[static_cast<size_t>(i)] = first_float_at_or_above_nits(pq_bin_code_to_nits(i));
  }
  return table;
}

void set_pixel(std::vector<uint8_t>& rgb, int width, int height, int x, int y, uint8_t r, uint8_t g, uint8_t b) {
  if (x < 0 || y < 0 || x >= width || y >= height) {
    return;
  }
  uint8_t* px = rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3;
  px[0] = r;
  px[1] = g;
  px[2] = b;
}

void draw_vline(std::vector<uint8_t>& rgb, int width, int height, int x, int y0, int y1, uint8_t r, uint8_t g, uint8_t b) {
  const int ya = std::max(0, y0);
  const int yb = std::min(height - 1, y1);
  for (int y = ya; y <= yb; ++y) {
    set_pixel(rgb, width, height, x, y, r, g, b);
  }
}

void draw_hline(std::vector<uint8_t>& rgb, int width, int height, int x0, int x1, int y, uint8_t r, uint8_t g, uint8_t b) {
  const int xa = std::max(0, x0);
  const int xb = std::min(width - 1, x1);
  for (int x = xa; x <= xb; ++x) {
    set_pixel(rgb, width, height, x, y, r, g, b);
  }
}

int pq_code_to_plot_x(float pq_code, int plot_x, int plot_w) {
  const float clamped = std::max(0.0F, std::min(pq_code, 1.0F));
  return plot_x + static_cast<int>(std::lround(clamped * static_cast<float>(plot_w - 1)));
}

int nits_tick_plot_x(float nits, int plot_x, int plot_w) {
  const float pq = hdr_color::linear_nits_to_pq_signal(std::max(0.0F, std::min(nits, kFixedAxisMaxNits)));
  return pq_code_to_plot_x(pq, plot_x, plot_w);
}

float peak_percent(const PaneHistogram& pane) {
  if (pane.valid_total == 0) {
    return 0.0F;
  }
  uint64_t peak = 0;
  for (uint64_t c : pane.bins) {
    peak = std::max(peak, c);
  }
  return 100.0F * static_cast<float>(peak) / static_cast<float>(pane.valid_total);
}

float round_percent_ceiling(float peak_percent) {
  if (peak_percent <= 0.0F) {
    return 100.0F;
  }
  static constexpr std::array<float, 8> kChoices{{1.0F, 2.0F, 5.0F, 10.0F, 20.0F, 25.0F, 50.0F, 100.0F}};
  for (float choice : kChoices) {
    if (peak_percent <= choice) {
      return choice;
    }
  }
  return 100.0F;
}

struct PanePlot {
  int plot_x{0};
  int plot_y{0};
  int plot_w{0};
  int plot_h{0};
};

void init_pane_plot(int pane_width, int pane_height, PanePlot& plot) {
  plot.plot_x = kDefaultAxisLabelMargin;
  plot.plot_y = kPlotTopMargin;
  plot.plot_w = std::max(1, pane_width - kDefaultAxisLabelMargin - 4);
  plot.plot_h = std::max(1, pane_height - kPlotBottomLegend - plot.plot_y);
}

void draw_percent_graticule(std::vector<uint8_t>& rgb, int pane_width, int pane_height, const PanePlot& plot, float ceiling) {
  const auto draw_tick = [&](float pct) {
    const float frac = (ceiling > 0.0F) ? (pct / ceiling) : 0.0F;
    const int y = plot.plot_y + static_cast<int>(std::lround((1.0F - frac) * static_cast<float>(plot.plot_h - 1)));
    draw_hline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_x + plot.plot_w - 1, y, 40, 40, 40);
    draw_hline(rgb, pane_width, pane_height, plot.plot_x - kAxisTickWidth, plot.plot_x - 1, y, 120, 120, 120);
  };
  draw_tick(ceiling);
  const float half = ceiling / 2.0F;
  const float quarter = ceiling / 4.0F;
  if (half > 0.0F && half < ceiling) {
    draw_tick(half);
  }
  if (quarter > 0.0F && quarter < half) {
    draw_tick(quarter);
  }
  draw_tick(0.0F);
}

void draw_nits_graticule(std::vector<uint8_t>& rgb, int pane_width, int pane_height, const PanePlot& plot) {
  for (const auto& tick : kAxisTicks) {
    const int x = nits_tick_plot_x(tick.nits, plot.plot_x, plot.plot_w);
    draw_vline(rgb, pane_width, pane_height, x, plot.plot_y, plot.plot_y + plot.plot_h - 1, 40, 40, 40);
    draw_hline(rgb, pane_width, pane_height, x, x + kAxisTickWidth - 1, plot.plot_y + plot.plot_h - 1, 120, 120, 120);
  }
}

void raster_histogram_pane(const PaneHistogram& pane, int pane_width, int pane_height, float percent_ceiling, std::vector<uint8_t>& rgb) {
  rgb.assign(static_cast<size_t>(pane_width) * static_cast<size_t>(pane_height) * 3, 0);
  PanePlot plot;
  init_pane_plot(pane_width, pane_height, plot);
  draw_nits_graticule(rgb, pane_width, pane_height, plot);
  draw_percent_graticule(rgb, pane_width, pane_height, plot, percent_ceiling);

  if (pane.valid_total == 0) {
    const int msg_y = plot.plot_y + plot.plot_h / 2;
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_w - 8, msg_y, 80, 80, 80);
    return;
  }

  const float denom = static_cast<float>(pane.valid_total);
  const float inv_ceiling = (percent_ceiling > 0.0F) ? (1.0F / percent_ceiling) : 0.0F;
  for (int bin = 0; bin < kBinCount; ++bin) {
    const uint64_t count = pane.bins[static_cast<size_t>(bin)];
    if (count == 0) {
      continue;
    }
    const float pct = 100.0F * static_cast<float>(count) / denom;
    const float bar_frac = std::min(1.0F, pct * inv_ceiling);
    const int bar_h = std::max(1, static_cast<int>(std::lround(bar_frac * static_cast<float>(plot.plot_h))));
    const int x0 = pq_code_to_plot_x(static_cast<float>(bin) / static_cast<float>(kBinCount), plot.plot_x, plot.plot_w);
    const int x1 = pq_code_to_plot_x(static_cast<float>(bin + 1) / static_cast<float>(kBinCount), plot.plot_x, plot.plot_w);
    const int y0 = plot.plot_y + plot.plot_h - bar_h;
    for (int x = x0; x <= x1; ++x) {
      draw_vline(rgb, pane_width, pane_height, x, y0, plot.plot_y + plot.plot_h - 1, 170, 200, 255);
    }
  }
}

void fill_row_context(hdr_luminance_scope_row::RowScanContext& ctx, const AVFrame& frame, const SampleBounds& bounds, AVColorTransferCharacteristic trc, float sdr_white_nits) {
  ctx.base = frame.data[0];
  ctx.linesize = frame.linesize[0];
  ctx.bounds_x0 = bounds.x0;
  ctx.bounds_x1 = bounds.x1;
  ctx.trc = trc;
  ctx.rgb_lut = hdr_color::hdr_rgb48_linearization_lut(trc);
  ctx.sdr_white_nits = sdr_white_nits;
  ctx.primaries = frame.color_primaries;
}

void accumulate_bounds_scalar(const AVFrame& frame, const ConversionFit fit, const int content_w, const int content_h, const AVColorTransferCharacteristic trc, const float sdr_white_nits,
                              const hdr_luminance_scope_row::SampleBounds& bounds, PaneHistogram& out) {
  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr) {
    return;
  }
  if (!hdr_metadata::is_native_comparison_transfer(trc)) {
    return;
  }
  for (int sy = bounds.y0; sy < bounds.y1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(sy) * frame.linesize[0]);
    for (int x = bounds.x0; x < bounds.x1; ++x) {
      if (!hdr_luminance_waveform::is_sampleable_canvas_pixel(fit, frame.width, frame.height, content_w, content_h, x, sy)) {
        continue;
      }
      const uint16_t* pixel = row + x * 3;
      const auto photometry = hdr_color::hdr_rgb48_pixel_photometry(pixel[0], pixel[1], pixel[2], trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, frame.color_primaries);
      const int bin = bin_index_for_display_nits(photometry.y_bt2020_nits);
      ++out.bins[static_cast<size_t>(bin)];
      ++out.valid_total;
    }
  }
}

constexpr int kMaxHistogramRowWorkers = 4;
constexpr int kMinHistogramRowsForParallel = 128;
constexpr int kMinHistogramPixelsForParallel = 512 * 512;

// Positive binary32 bit patterns sort in luminance order. Use the exponent
// and five leading fraction bits to find the last possible bin in a bucket,
// then compare against the original thresholds for exact upper-bin ties.
struct BinLookup {
  static constexpr int shift = 23 - 5;
  static_assert(sizeof(float) == sizeof(uint32_t) && std::numeric_limits<float>::is_iec559, "binary32 required");
  static_assert(kBinCount <= 256, "bin indices must fit in one byte");
  const std::array<float, kBinCount>& mins = bin_min_nits_inclusive();
  std::array<uint8_t, 1 << (31 - shift)> last{};

  static uint32_t bucket(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits >> shift;
  }

  BinLookup() {
    int bin = 0;
    for (size_t i = 0; i < last.size(); ++i) {
      while (bin + 1 < kBinCount && bucket(mins[bin + 1]) <= i) {
        ++bin;
      }
      last[i] = static_cast<uint8_t>(bin);
    }
  }

  int index(float nits) const {
    const uint32_t key = bucket(nits);
    if (key >= last.size()) {
      return 0;  // Sign bit set, including negative zero.
    }
    int bin = last[key];
    while (bin > 0 && nits < mins[bin]) {
      --bin;
    }
    return bin;
  }
};

const BinLookup& bin_lookup() {
  static const BinLookup lookup;
  return lookup;
}

void accumulate_row_range(const hdr_luminance_scope_row::RowScanContext& ctx, const int sy0, const int sy1, PaneHistogram& out) {
  const auto& lookup = bin_lookup();
  for (int sy = sy0; sy < sy1; ++sy) {
    hdr_luminance_scope_row::visit_row_display_y_nits(ctx, sy, [&](int, float y_nits) {
      const int bin = lookup.index(y_nits);
      ++out.bins[static_cast<size_t>(bin)];
    });
  }
  out.valid_total += static_cast<uint64_t>(sy1 - sy0) * (ctx.bounds_x1 - ctx.bounds_x0);
}

void merge_pane_histogram(PaneHistogram& into, const PaneHistogram& part) {
  for (size_t i = 0; i < into.bins.size(); ++i) {
    into.bins[i] += part.bins[i];
  }
  into.valid_total += part.valid_total;
}

int effective_histogram_row_workers(const int sample_rows, const int sample_width, const int force_row_workers) {
  if (force_row_workers == 1 || sample_rows <= 0 || sample_width <= 0) {
    return 1;
  }
  // Tests name a pool of 2–4 (values above the cap clamp). RowWorkers then limits active slices to the row count.
  if (force_row_workers >= 2) {
    return std::min(force_row_workers, kMaxHistogramRowWorkers);
  }
  const unsigned int hc = std::thread::hardware_concurrency();
  if (hc == 0U) {
    return 1;
  }
  int budget = std::min(kMaxHistogramRowWorkers, static_cast<int>(hc / 2));
  if (budget < 2) {
    return 1;
  }
  if (sample_rows < kMinHistogramRowsForParallel) {
    return 1;
  }
  const long long pixels = static_cast<long long>(sample_rows) * static_cast<long long>(sample_width);
  if (pixels < kMinHistogramPixelsForParallel) {
    return 1;
  }
  budget = std::min(budget, sample_rows);
  return std::max(1, budget);
}

struct HistogramWorkerSlot {
  std::unique_ptr<RowWorkers> pool;
  int pool_size{0};
};

HistogramWorkerSlot& histogram_worker_slot() {
  thread_local HistogramWorkerSlot slot;
  return slot;
}

RowWorkers& histogram_row_workers(const int worker_count) {
  HistogramWorkerSlot& slot = histogram_worker_slot();
  if (!slot.pool || slot.pool_size != worker_count) {
    slot.pool = std::make_unique<RowWorkers>(worker_count);
    slot.pool_size = worker_count;
  }
  return *slot.pool;
}

void release_histogram_row_workers_tls() {
  HistogramWorkerSlot& slot = histogram_worker_slot();
  slot.pool.reset();
  slot.pool_size = 0;
}

std::array<PaneHistogram, kMaxHistogramRowWorkers>& histogram_worker_partials() {
  thread_local std::array<PaneHistogram, kMaxHistogramRowWorkers> partials{};
  return partials;
}

bool prepare_row_accumulation_context(const AVFrame& frame, const AVColorTransferCharacteristic trc, const float sdr_white_nits, const hdr_luminance_scope_row::SampleBounds& bounds, hdr_luminance_scope_row::RowScanContext& ctx_out) {
  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr) {
    return false;
  }
  if (!hdr_metadata::is_native_comparison_transfer(trc)) {
    return false;
  }
  fill_row_context(ctx_out, frame, bounds, trc, sdr_white_nits);
  return true;
}

void accumulate_bounds_row_scan(const AVFrame& frame, const AVColorTransferCharacteristic trc, const float sdr_white_nits, const hdr_luminance_scope_row::SampleBounds& bounds, PaneHistogram& out, const int force_row_workers) {
  // Cleared on the submitter before validation. The callback captures this array; workers must not look up their own thread-local copy.
  std::array<uint8_t, 4>& submitter_slots = histogram_dispatch_slots();
  submitter_slots.fill(0);
  hdr_luminance_scope_row::RowScanContext ctx;
  if (!prepare_row_accumulation_context(frame, trc, sdr_white_nits, bounds, ctx)) {
    return;
  }
  const int row_count = bounds.y1 - bounds.y0;
  const int sample_width = bounds.x1 - bounds.x0;
  const int worker_count = effective_histogram_row_workers(row_count, sample_width, force_row_workers);
  if (worker_count <= 1) {
    accumulate_row_range(ctx, bounds.y0, bounds.y1, out);
    return;
  }
  RowWorkers& workers = histogram_row_workers(worker_count);
  std::array<PaneHistogram, kMaxHistogramRowWorkers>& partials = histogram_worker_partials();
  for (int i = 0; i < worker_count; ++i) {
    partials[static_cast<size_t>(i)] = {};
  }
  workers.run_static_indexed(row_count, [&](const int start_row, const int end_row, const int worker_idx) {
    if (worker_idx < 0 || worker_idx >= worker_count) {
      return;
    }
    submitter_slots[static_cast<size_t>(worker_idx)] = 1;
    PaneHistogram& local = partials[static_cast<size_t>(worker_idx)];
    const int sy0 = bounds.y0 + start_row;
    const int sy1 = bounds.y0 + end_row;
    accumulate_row_range(ctx, sy0, sy1, local);
  });
  for (int i = 0; i < worker_count; ++i) {
    merge_pane_histogram(out, partials[static_cast<size_t>(i)]);
  }
}

}  // namespace

const std::array<float, kBinCount>& bin_min_nits_inclusive() {
  static const std::array<float, kBinCount> table = build_bin_min_nits();
  return table;
}

int bin_index_for_display_nits(float nits) {
  return bin_lookup().index(nits);
}

float percent_of_valid(const uint64_t bin_count, const uint64_t valid_total) {
  if (valid_total == 0) {
    return 0.0F;
  }
  return 100.0F * static_cast<float>(bin_count) / static_cast<float>(valid_total);
}

float shared_percent_axis_ceiling(const HistogramData& data) {
  const float left_peak = peak_percent(data.left);
  const float right_peak = peak_percent(data.right);
  if (data.left.valid_total == 0 && data.right.valid_total == 0) {
    return 100.0F;
  }
  return round_percent_ceiling(std::max(left_peak, right_peak));
}

void accumulate_pane_histogram_scalar_baseline(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, const AVColorTransferCharacteristic trc,
                                               PaneHistogram& out, const float sdr_white_nits) {
  out = {};
  const hdr_luminance_scope_row::SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds_scalar(frame, fit, content_w, content_h, trc, sdr_white_nits, bounds, out);
}

void accumulate_pane_histogram_serial_row_scan(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, const AVColorTransferCharacteristic trc,
                                               PaneHistogram& out, const float sdr_white_nits) {
  out = {};
  const hdr_luminance_scope_row::SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds_row_scan(frame, trc, sdr_white_nits, bounds, out, 1);
}

void accumulate_pane_histogram_with_row_workers(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, const AVColorTransferCharacteristic trc,
                                                PaneHistogram& out, const int force_row_workers, const float sdr_white_nits) {
  out = {};
  const hdr_luminance_scope_row::SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds_row_scan(frame, trc, sdr_white_nits, bounds, out, force_row_workers);
}

std::array<uint8_t, 4>& histogram_dispatch_slots() {
  // One array per submitting thread. RowWorkers joins before that thread reads the marks.
  thread_local std::array<uint8_t, 4> slots{};
  return slots;
}

const std::array<uint8_t, 4>& last_histogram_dispatch_slots() {
  return histogram_dispatch_slots();
}

void release_histogram_row_workers() {
  release_histogram_row_workers_tls();
}

void accumulate_pane_histogram_optimized(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, const AVColorTransferCharacteristic trc,
                                         PaneHistogram& out, const float sdr_white_nits) {
  accumulate_pane_histogram_with_row_workers(frame, horizon, fit, content_w, content_h, trc, out, 0, sdr_white_nits);
}

void accumulate_pane_histogram(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, const AVColorTransferCharacteristic trc, PaneHistogram& out,
                               const float sdr_white_nits) {
  accumulate_pane_histogram_optimized(frame, horizon, fit, content_w, content_h, trc, out, sdr_white_nits);
}

void compute_histogram_data(const AVFrame& left, const AVFrame& right, const ConversionFit fit, const int left_content_w, const int left_content_h, const int right_content_w, const int right_content_h,
                            const int roi_x, const int roi_y, const int roi_w, const int roi_h, HistogramData& out, const float sdr_white_nits) {
  out = {};
  const AVColorTransferCharacteristic left_trc = hdr_metadata::is_native_comparison_transfer(left.color_trc) ? left.color_trc : AVCOL_TRC_UNSPECIFIED;
  const AVColorTransferCharacteristic right_trc = hdr_metadata::is_native_comparison_transfer(right.color_trc) ? right.color_trc : AVCOL_TRC_UNSPECIFIED;
  const WaveformHorizon horizon = shared_waveform_horizon(left.width, left.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_histogram(left, horizon, fit, left_content_w, left_content_h, left_trc, out.left, sdr_white_nits);
  const WaveformHorizon right_horizon = shared_waveform_horizon(right.width, right.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_histogram(right, right_horizon, fit, right_content_w, right_content_h, right_trc, out.right, sdr_white_nits);
}

std::string build_window_title_suffix(const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc, const HistogramData& data) {
  std::string trc_label = hdr_color::native_hdr_transfer_label(left_trc);
  if (left_trc != right_trc) {
    trc_label = "L " + trc_label + " / R " + hdr_color::native_hdr_transfer_label(right_trc);
  }
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%s — L %llu px / R %llu px", trc_label.c_str(), static_cast<unsigned long long>(data.left.valid_total), static_cast<unsigned long long>(data.right.valid_total));
  return buf;
}

bool build_hstack_histogram_bitmap(const HistogramData& data, const int pane_width, const int pane_height, std::vector<uint8_t>& rgb, HstackLayout& layout_out, std::string& title_suffix_out,
                                   const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc) {
  layout_out = hstack_layout(pane_width, pane_height);
  rgb.assign(static_cast<size_t>(layout_out.out_width) * static_cast<size_t>(layout_out.out_height) * 3, 0);
  const float ceiling = shared_percent_axis_ceiling(data);
  std::vector<uint8_t> pane_rgb;
  raster_histogram_pane(data.left, pane_width, pane_height, ceiling, pane_rgb);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.left_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3, static_cast<size_t>(pane_width) * 3);
  }
  raster_histogram_pane(data.right, pane_width, pane_height, ceiling, pane_rgb);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.right_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3, static_cast<size_t>(pane_width) * 3);
  }
  title_suffix_out = build_window_title_suffix(left_trc, right_trc, data);
  return true;
}

}  // namespace hdr_luminance_histogram