#include "hdr_vectorscope.h"
#include "hdr_color.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_metadata.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

namespace hdr_vectorscope {

namespace {

using namespace hdr_luminance_waveform;
using namespace hdr_vectorscope_color;
using SampleBounds = hdr_luminance_scope_row::SampleBounds;

constexpr int kProjectionBatchSize = 128;
constexpr int kMaxVectorscopeRowWorkers = 4;
constexpr int kMinVectorscopeRowsForParallel = 128;
constexpr int kMinVectorscopePixelsForParallel = 512 * 512;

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

struct PanePlot {
  int plot_x{0};
  int plot_y{0};
  int plot_size{0};
};

void init_square_pane_plot(int pane_width, int pane_height, PanePlot& plot) {
  const int margin = kDefaultAxisLabelMargin;
  const int usable_w = std::max(1, pane_width - margin - 4);
  const int usable_h = std::max(1, pane_height - kPlotBottomLegend - kPlotTopMargin);
  plot.plot_size = std::max(1, std::min(usable_w, usable_h));
  plot.plot_x = margin + (usable_w - plot.plot_size) / 2;
  plot.plot_y = kPlotTopMargin + (usable_h - plot.plot_size) / 2;
}

ReferenceTransfer reference_transfer_for_mode(PaneMode mode) {
  return mode == PaneMode::NativeHlg ? ReferenceTransfer::Hlg75 : ReferenceTransfer::Pq58;
}

void draw_reference_marks(std::vector<uint8_t>& rgb, int pane_width, int pane_height, const PanePlot& plot, PaneMode mode) {
  if (mode == PaneMode::Unavailable) {
    return;
  }
  const ReferenceTransfer ref = reference_transfer_for_mode(mode);
  const auto& bars = reference_bars(ref);
  for (const ReferenceBar& bar : bars) {
    const int px = plot_x_for_cb_index(bar.cb_idx, plot.plot_x, plot.plot_size);
    const int py = plot_y_for_cr_index(bar.cr_idx, plot.plot_y, plot.plot_size);
    // Neutral sits on the gray axis crosshair; draw it blue so the center target stays distinguishable.
    const uint8_t mr = std::strcmp(bar.name, "gray") == 0 ? 70 : 180;
    const uint8_t mg = std::strcmp(bar.name, "gray") == 0 ? 130 : 220;
    const uint8_t mb = std::strcmp(bar.name, "gray") == 0 ? 230 : 120;
    draw_hline(rgb, pane_width, pane_height, px - 2, px + 2, py, mr, mg, mb);
    draw_vline(rgb, pane_width, pane_height, px, py - 2, py + 2, mr, mg, mb);
  }
}

void draw_square_graticule(std::vector<uint8_t>& rgb, int pane_width, int pane_height, const PanePlot& plot) {
  const int center_x = plot_x_for_cb_index(kNeutralIndex, plot.plot_x, plot.plot_size);
  const int center_y = plot_y_for_cr_index(kNeutralIndex, plot.plot_y, plot.plot_size);
  draw_vline(rgb, pane_width, pane_height, center_x, plot.plot_y, plot.plot_y + plot.plot_size - 1, 80, 80, 80);
  draw_hline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_x + plot.plot_size - 1, center_y, 80, 80, 80);
  const int edge = 2;
  draw_vline(rgb, pane_width, pane_height, plot.plot_x + edge, plot.plot_y, plot.plot_y + plot.plot_size - 1, 40, 40, 40);
  draw_vline(rgb, pane_width, pane_height, plot.plot_x + plot.plot_size - 1 - edge, plot.plot_y, plot.plot_y + plot.plot_size - 1, 40, 40, 40);
  draw_hline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_x + plot.plot_size - 1, plot.plot_y + edge, 40, 40, 40);
  draw_hline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_x + plot.plot_size - 1, plot.plot_y + plot.plot_size - 1 - edge, 40, 40, 40);
}

uint8_t density_brightness(uint64_t count, uint64_t peak) {
  if (count == 0 || peak == 0) {
    return 0;
  }
  const float normalized = std::log1p(static_cast<float>(count)) / std::log1p(static_cast<float>(peak));
  return static_cast<uint8_t>(std::lround(std::min(1.0F, normalized) * 255.0F));
}

void raster_density_trace(const PaneVectorscope& pane, int pane_width, int pane_height, uint64_t shared_peak, std::vector<uint8_t>& rgb) {
  if (pane.mode == PaneMode::Unavailable || pane.bins.empty()) {
    return;
  }
  PanePlot plot;
  init_square_pane_plot(pane_width, pane_height, plot);
  if (pane.valid_total == 0) {
    return;
  }
  const size_t plot_pixels = static_cast<size_t>(plot.plot_size) * static_cast<size_t>(plot.plot_size);
  std::vector<uint8_t> merged(plot_pixels, 0);
  for (int cr = 0; cr < kGridSize; ++cr) {
    for (int cb = 0; cb < kGridSize; ++cb) {
      const uint64_t count = pane.bins[static_cast<size_t>(flat_bin_index(cb, cr))];
      if (count == 0) {
        continue;
      }
      const uint8_t v = density_brightness(count, shared_peak);
      const int px = plot_x_for_cb_index(cb, plot.plot_x, plot.plot_size);
      const int py = plot_y_for_cr_index(cr, plot.plot_y, plot.plot_size);
      const int lx = px - plot.plot_x;
      const int ly = py - plot.plot_y;
      if (lx < 0 || ly < 0 || lx >= plot.plot_size || ly >= plot.plot_size) {
        continue;
      }
      const size_t li = static_cast<size_t>(ly) * static_cast<size_t>(plot.plot_size) + static_cast<size_t>(lx);
      merged[li] = std::max(merged[li], v);
    }
  }
  for (int ly = 0; ly < plot.plot_size; ++ly) {
    for (int lx = 0; lx < plot.plot_size; ++lx) {
      const uint8_t v = merged[static_cast<size_t>(ly) * static_cast<size_t>(plot.plot_size) + static_cast<size_t>(lx)];
      if (v == 0) {
        continue;
      }
      set_pixel(rgb, pane_width, pane_height, plot.plot_x + lx, plot.plot_y + ly, v, v, static_cast<uint8_t>(std::min(255, static_cast<int>(v) + 40)));
    }
  }
}

void raster_vectorscope_pane(const PaneVectorscope& pane, int pane_width, int pane_height, uint64_t shared_peak, std::vector<uint8_t>& rgb) {
  rgb.assign(static_cast<size_t>(pane_width) * static_cast<size_t>(pane_height) * 3, 0);
  PanePlot plot;
  init_square_pane_plot(pane_width, pane_height, plot);
  draw_square_graticule(rgb, pane_width, pane_height, plot);
  if (pane.mode == PaneMode::Unavailable) {
    const int msg_y = plot.plot_y + plot.plot_size / 2;
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_size - 8, msg_y, 120, 80, 80);
    return;
  }
  draw_reference_marks(rgb, pane_width, pane_height, plot, pane.mode);
  if (pane.valid_total == 0) {
    const int msg_y = plot.plot_y + plot.plot_size / 2;
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_size - 8, msg_y, 80, 80, 80);
    return;
  }
  raster_density_trace(pane, pane_width, pane_height, shared_peak, rgb);
}

std::array<uint8_t, 4>& vectorscope_dispatch_slots() {
  thread_local std::array<uint8_t, 4> slots{};
  return slots;
}

struct ScanContext {
  const uint8_t* base{nullptr};
  int linesize{0};
  int bounds_x0{0};
  int bounds_x1{0};
  ConversionFit fit{ConversionFit::Stretch};
  int frame_w{0};
  int frame_h{0};
  int content_w{0};
  int content_h{0};
  PaneMode mode{PaneMode::Unavailable};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
  AVColorPrimaries primaries{AVCOL_PRI_UNSPECIFIED};
};

constexpr double kRgb48ToUnit = 1.0 / 65535.0;

inline void load_rgb48_unit_batch(const uint16_t* pixels, int count, double* r, double* g, double* b) {
  for (int i = 0; i < count; ++i) {
    r[i] = static_cast<double>(pixels[i * 3 + 0]) * kRgb48ToUnit;
    g[i] = static_cast<double>(pixels[i * 3 + 1]) * kRgb48ToUnit;
    b[i] = static_cast<double>(pixels[i * 3 + 2]) * kRgb48ToUnit;
  }
}

// Regular RGB-to-Cb/Cr projection. Its outputs are the only inputs to bin rounding.
inline void project_bt2020_cb_cr_batch(const double* __restrict r, const double* __restrict g, const double* __restrict b, int count, double* __restrict cb_out, double* __restrict cr_out) {
  for (int i = 0; i < count; ++i) {
    const double y = kKr * r[i] + kKg * g[i] + kKb * b[i];
    cb_out[i] = (b[i] - y) / kCbDivisor;
    cr_out[i] = (r[i] - y) / kCrDivisor;
  }
}

inline void round_batch_cb_cr_to_indices(const double* cb_in, const double* cr_in, int count, int* cb_indices, int* cr_indices) {
  for (int i = 0; i < count; ++i) {
    cb_indices[i] = signal_to_bin_index_double(cb_in[i]);
    cr_indices[i] = signal_to_bin_index_double(cr_in[i]);
  }
}

inline void project_batch_cb_cr_indices(const uint16_t* pixels, int count, int* cb_indices, int* cr_indices) {
  alignas(32) double r[kProjectionBatchSize];
  alignas(32) double g[kProjectionBatchSize];
  alignas(32) double b[kProjectionBatchSize];
  alignas(32) double cb[kProjectionBatchSize];
  alignas(32) double cr[kProjectionBatchSize];
  load_rgb48_unit_batch(pixels, count, r, g, b);
  project_bt2020_cb_cr_batch(r, g, b, count, cb, cr);
  round_batch_cb_cr_to_indices(cb, cr, count, cb_indices, cr_indices);
}

inline void project_batch_sdr_to_pq_cb_cr(const uint16_t* pixels, int count, AVColorTransferCharacteristic trc, AVColorPrimaries primaries, float sdr_white_nits, int* cb_indices,
                                          int* cr_indices) {
  for (int i = 0; i < count; ++i, pixels += 3) {
    const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(pixels[0], pixels[1], pixels[2], trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, primaries);
    const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
    project_rgb48_to_bin_indices(pq[0], pq[1], pq[2], cb_indices[i], cr_indices[i]);
  }
}

void increment_bins_from_indices(PaneVectorscope& out, const int* cb_indices, const int* cr_indices, int count) {
  for (int i = 0; i < count; ++i) {
    ++out.bins[static_cast<size_t>(flat_bin_index(cb_indices[i], cr_indices[i]))];
    ++out.valid_total;
  }
}

void accumulate_row_range_native(const ScanContext& ctx, int sy0, int sy1, PaneVectorscope& out) {
  alignas(32) int cb_idx[kProjectionBatchSize];
  alignas(32) int cr_idx[kProjectionBatchSize];
  for (int sy = sy0; sy < sy1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(sy) * ctx.linesize);
    int x = ctx.bounds_x0;
    while (x < ctx.bounds_x1) {
      int batch_count = 0;
      while (x < ctx.bounds_x1 && batch_count < kProjectionBatchSize) {
        if (is_sampleable_canvas_pixel(ctx.fit, ctx.frame_w, ctx.frame_h, ctx.content_w, ctx.content_h, x, sy)) {
          const uint16_t* pixel = row + x * 3;
          if (ctx.mode == PaneMode::SdrToPq) {
            const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(pixel[0], pixel[1], pixel[2], ctx.trc, hdr_color::kHlgReferencePeakNits, ctx.sdr_white_nits, ctx.primaries);
            const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
            project_rgb48_to_bin_indices(pq[0], pq[1], pq[2], cb_idx[batch_count], cr_idx[batch_count]);
          } else {
            project_rgb48_to_bin_indices(pixel[0], pixel[1], pixel[2], cb_idx[batch_count], cr_idx[batch_count]);
          }
          ++batch_count;
        }
        ++x;
      }
      if (batch_count > 0) {
        increment_bins_from_indices(out, cb_idx, cr_idx, batch_count);
      }
    }
  }
}

void accumulate_row_range_optimized(const ScanContext& ctx, int sy0, int sy1, PaneVectorscope& out) {
  alignas(32) int cb_idx[kProjectionBatchSize];
  alignas(32) int cr_idx[kProjectionBatchSize];
  alignas(32) uint16_t gather[kProjectionBatchSize * 3];
  for (int sy = sy0; sy < sy1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(sy) * ctx.linesize);
    int x = ctx.bounds_x0;
    while (x < ctx.bounds_x1) {
      int batch_count = 0;
      while (x < ctx.bounds_x1 && batch_count < kProjectionBatchSize) {
        if (is_sampleable_canvas_pixel(ctx.fit, ctx.frame_w, ctx.frame_h, ctx.content_w, ctx.content_h, x, sy)) {
          const uint16_t* pixel = row + x * 3;
          gather[batch_count * 3 + 0] = pixel[0];
          gather[batch_count * 3 + 1] = pixel[1];
          gather[batch_count * 3 + 2] = pixel[2];
          ++batch_count;
        }
        ++x;
      }
      if (batch_count == 0) {
        continue;
      }
      if (ctx.mode == PaneMode::SdrToPq) {
        project_batch_sdr_to_pq_cb_cr(gather, batch_count, ctx.trc, ctx.primaries, ctx.sdr_white_nits, cb_idx, cr_idx);
      } else {
        project_batch_cb_cr_indices(gather, batch_count, cb_idx, cr_idx);
      }
      increment_bins_from_indices(out, cb_idx, cr_idx, batch_count);
    }
  }
}

void merge_pane_vectorscope(PaneVectorscope& into, const PaneVectorscope& part) {
  for (size_t i = 0; i < into.bins.size(); ++i) {
    into.bins[i] += part.bins[i];
  }
  into.valid_total += part.valid_total;
}

int effective_vectorscope_row_workers(int sample_rows, int sample_width, int force_row_workers) {
  if (force_row_workers == 1 || sample_rows <= 0 || sample_width <= 0) {
    return 1;
  }
  if (force_row_workers >= 2) {
    return std::min(force_row_workers, kMaxVectorscopeRowWorkers);
  }
  const unsigned int hc = std::thread::hardware_concurrency();
  if (hc == 0U) {
    return 1;
  }
  int budget = std::min(kMaxVectorscopeRowWorkers, static_cast<int>(hc / 2));
  if (budget < 2) {
    return 1;
  }
  if (sample_rows < kMinVectorscopeRowsForParallel) {
    return 1;
  }
  const long long pixels = static_cast<long long>(sample_rows) * static_cast<long long>(sample_width);
  if (pixels < kMinVectorscopePixelsForParallel) {
    return 1;
  }
  budget = std::min(budget, sample_rows);
  return std::max(1, budget);
}

struct VectorscopeWorkerSlot {
  std::unique_ptr<RowWorkers> pool;
  int pool_size{0};
};

VectorscopeWorkerSlot& vectorscope_worker_slot() {
  thread_local VectorscopeWorkerSlot slot;
  return slot;
}

RowWorkers& vectorscope_row_workers(int worker_count) {
  VectorscopeWorkerSlot& slot = vectorscope_worker_slot();
  if (!slot.pool || slot.pool_size != worker_count) {
    slot.pool = std::make_unique<RowWorkers>(worker_count);
    slot.pool_size = worker_count;
  }
  return *slot.pool;
}

std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& vectorscope_worker_partials() {
  thread_local std::array<PaneVectorscope, kMaxVectorscopeRowWorkers> partials{};
  return partials;
}

bool prepare_scan_context(const AVFrame& frame, const SampleBounds& bounds, ConversionFit fit, int content_w, int content_h, PaneVectorscope& pane, float sdr_white_nits, ScanContext& ctx_out) {
  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr || pane.mode == PaneMode::Unavailable) {
    return false;
  }
  ctx_out.base = frame.data[0];
  ctx_out.linesize = frame.linesize[0];
  ctx_out.bounds_x0 = bounds.x0;
  ctx_out.bounds_x1 = bounds.x1;
  ctx_out.fit = fit;
  ctx_out.frame_w = frame.width;
  ctx_out.frame_h = frame.height;
  ctx_out.content_w = content_w;
  ctx_out.content_h = content_h;
  ctx_out.mode = pane.mode;
  ctx_out.sdr_white_nits = sdr_white_nits;
  ctx_out.trc = frame.color_trc;
  ctx_out.primaries = frame.color_primaries;
  return true;
}

void accumulate_bounds(const AVFrame& frame, ConversionFit fit, int content_w, int content_h, const SampleBounds& bounds, PaneVectorscope& pane, float sdr_white_nits, int force_row_workers,
                       bool use_optimized_batching) {
  ScanContext ctx;
  if (!prepare_scan_context(frame, bounds, fit, content_w, content_h, pane, sdr_white_nits, ctx)) {
    return;
  }
  std::array<uint8_t, 4>& submitter_slots = vectorscope_dispatch_slots();
  submitter_slots.fill(0);
  const int row_count = bounds.y1 - bounds.y0;
  const int sample_width = bounds.x1 - bounds.x0;
  const int worker_count = effective_vectorscope_row_workers(row_count, sample_width, force_row_workers);
  if (worker_count <= 1) {
    if (use_optimized_batching) {
      accumulate_row_range_optimized(ctx, bounds.y0, bounds.y1, pane);
    } else {
      accumulate_row_range_native(ctx, bounds.y0, bounds.y1, pane);
    }
    return;
  }
  RowWorkers& workers = vectorscope_row_workers(worker_count);
  std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& partials = vectorscope_worker_partials();
  for (int i = 0; i < worker_count; ++i) {
    partials[static_cast<size_t>(i)].bins.assign(kDensityBinCount, 0);
    partials[static_cast<size_t>(i)].valid_total = 0;
  }
  workers.run_static_indexed(row_count, [&](int start_row, int end_row, int worker_idx) {
    if (worker_idx < 0 || worker_idx >= worker_count) {
      return;
    }
    submitter_slots[static_cast<size_t>(worker_idx)] = 1;
    PaneVectorscope& local = partials[static_cast<size_t>(worker_idx)];
    const int sy0 = bounds.y0 + start_row;
    const int sy1 = bounds.y0 + end_row;
    if (use_optimized_batching) {
      accumulate_row_range_optimized(ctx, sy0, sy1, local);
    } else {
      accumulate_row_range_native(ctx, sy0, sy1, local);
    }
  });
  for (int i = 0; i < worker_count; ++i) {
    merge_pane_vectorscope(pane, partials[static_cast<size_t>(i)]);
  }
}

std::string primaries_label(AVColorPrimaries primaries) {
  if (primaries == AVCOL_PRI_BT709) {
    return "BT.709";
  }
  if (hdr_color::is_bt601_primaries(primaries)) {
    return "BT.601";
  }
  if (primaries == AVCOL_PRI_BT2020) {
    return "BT.2020";
  }
  return "SDR";
}

std::string transfer_label(AVColorTransferCharacteristic trc) {
  const char* label = hdr_color::native_hdr_transfer_label(trc);
  if (label == nullptr || label[0] == '\0' || label[0] == '?') {
    return "BT.709";
  }
  if (trc == AVCOL_TRC_BT709) {
    return "BT.709";
  }
  if (trc == AVCOL_TRC_SMPTE170M || trc == AVCOL_TRC_GAMMA28) {
    return std::string(label).substr(4);  // drop "SDR " prefix for pane label
  }
  if (trc == AVCOL_TRC_IEC61966_2_1) {
    return "sRGB";
  }
  return label;
}

}  // namespace

void PaneVectorscope::clear_bins() {
  if (bins.size() != kDensityBinCount) {
    bins.assign(kDensityBinCount, 0);
  } else {
    std::fill(bins.begin(), bins.end(), 0);
  }
  valid_total = 0;
}

int bin_index_for_cb_cr(int cb_idx, int cr_idx) { return flat_bin_index(cb_idx, cr_idx); }

PaneMode classify_pane_mode(const AVFrame& frame, std::string& unavailable_reason_out, std::string& pane_label_out) {
  unavailable_reason_out.clear();
  pane_label_out.clear();
  if (hdr_metadata::is_native_hdr_transfer(frame.color_trc)) {
    if (frame.color_primaries != AVCOL_PRI_BT2020) {
      unavailable_reason_out = "PQ/HLG requires BT.2020 primaries";
      return PaneMode::Unavailable;
    }
    if (frame.color_trc == AVCOL_TRC_SMPTE2084) {
      pane_label_out = "BT.2020 PQ signal";
      return PaneMode::NativePq;
    }
    pane_label_out = "BT.2020 HLG signal";
    return PaneMode::NativeHlg;
  }
  if (hdr_color::is_sdr_comparison_transfer(frame.color_trc)) {
    const bool primaries_ok = frame.color_primaries == AVCOL_PRI_BT709 || hdr_color::is_bt601_primaries(frame.color_primaries);
    if (!primaries_ok) {
      unavailable_reason_out = "unsupported SDR primaries for vectorscope";
      return PaneMode::Unavailable;
    }
    pane_label_out = primaries_label(frame.color_primaries) + " (" + transfer_label(frame.color_trc) + ") SDR → BT.2020 PQ";
    return PaneMode::SdrToPq;
  }
  unavailable_reason_out = "unsupported transfer for native HDR vectorscope";
  return PaneMode::Unavailable;
}

void accumulate_pane_vectorscope_scalar_baseline(const AVFrame& frame, const WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out, float sdr_white_nits) {
  out.clear_bins();
  std::string ignored_reason;
  std::string ignored_label;
  out.mode = classify_pane_mode(frame, ignored_reason, ignored_label);
  out.frame_trc = frame.color_trc;
  out.frame_primaries = frame.color_primaries;
  out.unavailable_reason = ignored_reason;
  out.pane_label = ignored_label;
  if (out.mode == PaneMode::Unavailable) {
    return;
  }
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds(frame, fit, content_w, content_h, bounds, out, sdr_white_nits, 1, false);
}

void accumulate_pane_vectorscope_serial_row_scan(const AVFrame& frame, const WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out, float sdr_white_nits) {
  accumulate_pane_vectorscope_scalar_baseline(frame, horizon, fit, content_w, content_h, out, sdr_white_nits);
}

void accumulate_pane_vectorscope_with_row_workers(const AVFrame& frame, const WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out, int force_row_workers,
                                                  float sdr_white_nits) {
  out.clear_bins();
  std::string unavailable;
  std::string label;
  out.mode = classify_pane_mode(frame, unavailable, label);
  out.unavailable_reason = unavailable;
  out.pane_label = label;
  out.frame_trc = frame.color_trc;
  out.frame_primaries = frame.color_primaries;
  if (out.mode == PaneMode::Unavailable) {
    return;
  }
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds(frame, fit, content_w, content_h, bounds, out, sdr_white_nits, force_row_workers, true);
}

void accumulate_pane_vectorscope_optimized(const AVFrame& frame, const WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out, float sdr_white_nits) {
  accumulate_pane_vectorscope_with_row_workers(frame, horizon, fit, content_w, content_h, out, 0, sdr_white_nits);
}

const std::array<uint8_t, 4>& last_vectorscope_dispatch_slots() { return vectorscope_dispatch_slots(); }

void release_vectorscope_row_workers() {
  VectorscopeWorkerSlot& slot = vectorscope_worker_slot();
  slot.pool.reset();
  slot.pool_size = 0;
}

uint64_t shared_density_peak(const VectorscopeData& data) {
  uint64_t peak = 0;
  const auto scan_pane = [&](const PaneVectorscope& pane) {
    if (pane.mode == PaneMode::Unavailable) {
      return;
    }
    for (uint64_t count : pane.bins) {
      peak = std::max(peak, count);
    }
  };
  scan_pane(data.left);
  scan_pane(data.right);
  return peak;
}

void compute_vectorscope_data(const AVFrame& left, const AVFrame& right, ConversionFit fit, int left_content_w, int left_content_h, int right_content_w, int right_content_h, int roi_x, int roi_y,
                              int roi_w, int roi_h, VectorscopeData& out, float sdr_white_nits) {
  out = {};
  out.left.bins.resize(kDensityBinCount);
  out.right.bins.resize(kDensityBinCount);
  const WaveformHorizon horizon = shared_waveform_horizon(left.width, left.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_vectorscope_optimized(left, horizon, fit, left_content_w, left_content_h, out.left, sdr_white_nits);
  const WaveformHorizon right_horizon = shared_waveform_horizon(right.width, right.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_vectorscope_optimized(right, right_horizon, fit, right_content_w, right_content_h, out.right, sdr_white_nits);
  out.shared_peak_count = shared_density_peak(out);
}

std::string build_window_title_suffix(const VectorscopeData& data) {
  const auto pane_token = [](const PaneVectorscope& pane) -> std::string {
    if (pane.mode == PaneMode::Unavailable) {
      if (!pane.unavailable_reason.empty()) {
        return std::string("unavailable: ") + pane.unavailable_reason;
      }
      return "unavailable";
    }
    return pane.pane_label;
  };
  char buf[160];
  std::snprintf(buf, sizeof(buf), "L: %s / R: %s — L %llu px / R %llu px", pane_token(data.left).c_str(), pane_token(data.right).c_str(), static_cast<unsigned long long>(data.left.valid_total),
                static_cast<unsigned long long>(data.right.valid_total));
  return buf;
}

bool vectorscope_data_equal(const VectorscopeData& a, const VectorscopeData& b) {
  if (a.shared_peak_count != b.shared_peak_count) {
    return false;
  }
  const auto pane_equal = [](const PaneVectorscope& l, const PaneVectorscope& r) {
    return l.mode == r.mode && l.valid_total == r.valid_total && l.bins == r.bins;
  };
  return pane_equal(a.left, b.left) && pane_equal(a.right, b.right);
}

bool build_hstack_vectorscope_bitmap(const VectorscopeData& data, int pane_width, int pane_height, std::vector<uint8_t>& rgb, HstackLayout& layout_out, std::string& title_suffix_out) {
  layout_out = hstack_layout(pane_width, pane_height);
  rgb.assign(static_cast<size_t>(layout_out.out_width) * static_cast<size_t>(layout_out.out_height) * 3, 0);
  const uint64_t peak = data.shared_peak_count > 0 ? data.shared_peak_count : shared_density_peak(data);
  std::vector<uint8_t> pane_rgb;
  raster_vectorscope_pane(data.left, pane_width, pane_height, peak, pane_rgb);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.left_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3,
                static_cast<size_t>(pane_width) * 3);
  }
  raster_vectorscope_pane(data.right, pane_width, pane_height, peak, pane_rgb);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.right_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3,
                static_cast<size_t>(pane_width) * 3);
  }
  title_suffix_out = build_window_title_suffix(data);
  return true;
}

}  // namespace hdr_vectorscope