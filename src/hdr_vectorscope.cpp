#include "hdr_vectorscope.h"
#include "hdr_color.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_metadata.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <thread>

namespace hdr_vectorscope {

namespace {

constexpr float kNorm = 1.0F / 65535.0F;
constexpr float kYr = 0.2627F;
constexpr float kYg = 0.6780F;
constexpr float kYb = 0.0593F;
constexpr float kCbDiv = 1.8814F;
constexpr float kCrDiv = 1.4746F;

using SampleBounds = hdr_luminance_scope_row::SampleBounds;

std::array<uint8_t, 4>& vectorscope_dispatch_slots() {
  thread_local std::array<uint8_t, 4> slots{};
  return slots;
}

int clamp_axis_bin(int v) {
  if (v < 0) {
    return 0;
  }
  if (v > kAxisBins - 1) {
    return kAxisBins - 1;
  }
  return v;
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

bool get_pixel(const std::vector<uint8_t>& rgb, const int width, const int height, const int x, const int y, uint8_t& r, uint8_t& g, uint8_t& b) {
  if (x < 0 || y < 0 || x >= width || y >= height) {
    return false;
  }
  const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3;
  r = rgb[off];
  g = rgb[off + 1];
  b = rgb[off + 2];
  return true;
}

void blend_marker_on_density(const uint8_t dr, const uint8_t dg, const uint8_t db, const uint8_t mr, const uint8_t mg, const uint8_t mb, uint8_t& out_r, uint8_t& out_g, uint8_t& out_b) {
  out_r = static_cast<uint8_t>(std::min(255, (static_cast<int>(dr) + mr + 1) / 2));
  out_g = static_cast<uint8_t>(std::min(255, (static_cast<int>(dg) + mg + 1) / 2));
  out_b = static_cast<uint8_t>(std::min(255, (static_cast<int>(db) + mb + 1) / 2));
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

int grid_to_plot_x(int cb, int plot_x, int plot_w) {
  return plot_x + (cb * std::max(0, plot_w - 1)) / (kAxisBins - 1);
}

float log_intensity(uint64_t count, uint64_t peak) {
  if (count == 0 || peak == 0) {
    return 0.0F;
  }
  const double num = std::log1p(static_cast<double>(count));
  const double den = std::log1p(static_cast<double>(peak));
  return static_cast<float>(num / den);
}

void draw_axis_graticule(std::vector<uint8_t>& rgb, int pane_width, int pane_height, const PanePlotGeometry& plot) {
  const int center_x = grid_to_plot_x(kAxisBins / 2, plot.plot_x, plot.plot_w);
  const int center_y = grid_cr_to_plot_y(kAxisBins / 2, plot.plot_y, plot.plot_h);
  draw_vline(rgb, pane_width, pane_height, center_x, plot.plot_y, plot.plot_y + plot.plot_h - 1, 40, 40, 40);
  draw_hline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_x + plot.plot_w - 1, center_y, 40, 40, 40);
  draw_hline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_x + plot.plot_w - 1, plot.plot_y + plot.plot_h - 1, 120, 120, 120);
  draw_vline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_y, plot.plot_y + plot.plot_h - 1, 120, 120, 120);
}

void marker_diamond_rgb(const size_t index, uint8_t& r, uint8_t& g, uint8_t& b) {
  static const uint8_t kColors[6][3] = {
      {255, 72, 72},
      {72, 255, 96},
      {72, 140, 255},
      {72, 240, 255},
      {255, 72, 255},
      {255, 232, 72},
  };
  const size_t slot = index < 6 ? index : 0;
  r = kColors[slot][0];
  g = kColors[slot][1];
  b = kColors[slot][2];
}

void draw_reference_markers(std::vector<uint8_t>& rgb, int pane_width, int pane_height, const PanePlotGeometry& plot, AVColorTransferCharacteristic trc, const uint8_t* heat, const int heat_w,
                            const int heat_h) {
  if (!hdr_metadata::is_native_hdr_transfer(trc)) {
    return;
  }
  const auto markers = reference_markers_for_transfer(trc);
  for (size_t i = 0; i < markers.size(); ++i) {
    const auto& marker = markers[i];
    uint8_t mr = 0;
    uint8_t mg = 0;
    uint8_t mb = 0;
    marker_diamond_rgb(i, mr, mg, mb);
    const int x = grid_to_plot_x(marker.cb, plot.plot_x, plot.plot_w);
    const int y = grid_cr_to_plot_y(marker.cr, plot.plot_y, plot.plot_h);
    for (int dy = -2; dy <= 2; ++dy) {
      for (int dx = -2; dx <= 2; ++dx) {
        const int manhattan = std::abs(dx) + std::abs(dy);
        if (manhattan < 2 || manhattan > 3) {
          continue;
        }
        const int px = x + dx;
        const int py = y + dy;
        const int plot_px = px - plot.plot_x;
        const int plot_py = py - plot.plot_y;
        const bool on_density = heat != nullptr && plot_px >= 0 && plot_px < heat_w && plot_py >= 0 && plot_py < heat_h &&
                                heat[static_cast<size_t>(plot_py) * static_cast<size_t>(heat_w) + static_cast<size_t>(plot_px)] > 0;
        if (on_density) {
          uint8_t dr = 0;
          uint8_t dg = 0;
          uint8_t db = 0;
          if (!get_pixel(rgb, pane_width, pane_height, px, py, dr, dg, db)) {
            continue;
          }
          uint8_t br = 0;
          uint8_t bg = 0;
          uint8_t bb = 0;
          blend_marker_on_density(dr, dg, db, mr, mg, mb, br, bg, bb);
          set_pixel(rgb, pane_width, pane_height, px, py, br, bg, bb);
        } else {
          set_pixel(rgb, pane_width, pane_height, px, py, mr, mg, mb);
        }
      }
    }
  }
}

void raster_vectorscope_pane(const PaneVectorscope& pane, int pane_width, int pane_height, uint64_t density_peak, std::vector<uint8_t>& rgb, AVColorTransferCharacteristic trc) {
  rgb.assign(static_cast<size_t>(pane_width) * static_cast<size_t>(pane_height) * 3, 0);
  const PanePlotGeometry plot = pane_plot_geometry(pane_width, pane_height);
  draw_axis_graticule(rgb, pane_width, pane_height, plot);

  if (pane.availability == PaneAvailability::Unsupported) {
    const int msg_y = plot.plot_y + plot.plot_h / 2;
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_w - 8, msg_y - 6, 180, 60, 60);
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_w - 8, msg_y, 120, 120, 120);
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_w - 8, msg_y + 6, 180, 60, 60);
    return;
  }

  if (pane.valid_total == 0) {
    const int msg_y = plot.plot_y + plot.plot_h / 2;
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_w - 8, msg_y, 80, 80, 80);
    return;
  }

  if (pane.bins.size() != static_cast<size_t>(kBinCount)) {
    return;
  }

  std::vector<uint8_t> heat(static_cast<size_t>(plot.plot_w) * static_cast<size_t>(plot.plot_h), 0);
  for (int cr = 0; cr < kAxisBins; ++cr) {
    for (int cb = 0; cb < kAxisBins; ++cb) {
      const uint64_t count = pane.bins[static_cast<size_t>(cb + cr * kAxisBins)];
      if (count == 0) {
        continue;
      }
      const float intensity = log_intensity(count, density_peak);
      const uint8_t v = static_cast<uint8_t>(std::min(255.0F, static_cast<float>(std::lround(intensity * 255.0F))));
      if (v == 0) {
        continue;
      }
      const int px = (cb * std::max(0, plot.plot_w - 1)) / (kAxisBins - 1);
      const int py = (cr * std::max(0, plot.plot_h - 1)) / (kAxisBins - 1);
      const size_t idx = static_cast<size_t>(py) * static_cast<size_t>(plot.plot_w) + static_cast<size_t>(px);
      if (v > heat[idx]) {
        heat[idx] = v;
      }
    }
  }
  for (int py = 0; py < plot.plot_h; ++py) {
    for (int px = 0; px < plot.plot_w; ++px) {
      const uint8_t v = heat[static_cast<size_t>(py) * static_cast<size_t>(plot.plot_w) + static_cast<size_t>(px)];
      if (v == 0) {
        continue;
      }
      set_pixel(rgb, pane_width, pane_height, plot.plot_x + px, plot.plot_y + py, v, v, static_cast<uint8_t>(std::min(255, static_cast<int>(v) + 40)));
    }
  }
  draw_reference_markers(rgb, pane_width, pane_height, plot, trc, heat.data(), plot.plot_w, plot.plot_h);
}

constexpr int kMaxVectorscopeRowWorkers = 4;
constexpr int kMinVectorscopeRowsForParallel = 128;
constexpr int kMinVectorscopePixelsForParallel = 512 * 512;
constexpr int kProjectionBatch = 64;

struct RowContext {
  const uint8_t* base{nullptr};
  int linesize{0};
  int bounds_x0{0};
  int bounds_x1{0};
  ConversionFit fit{ConversionFit::Stretch};
  int frame_w{0};
  int frame_h{0};
  int content_w{0};
  int content_h{0};
};

int project_rgb48_span_to_bin_indices_internal(const uint16_t* row, const int x0, const int count, uint32_t* out_bins) {
  uint16_t rs[kProjectionBatch];
  uint16_t gs[kProjectionBatch];
  uint16_t bs[kProjectionBatch];
  for (int i = 0; i < count; ++i) {
    const uint16_t* px = row + (x0 + i) * 3;
    rs[i] = px[0];
    gs[i] = px[1];
    bs[i] = px[2];
  }
  project_rgb48_batch_table6(rs, gs, bs, count, out_bins);
  return count;
}

void project_row_batch_to_bins(const uint16_t* row, const RowContext& ctx, const int /*sy*/, const int x0, const int x1, uint32_t* out_bins, int& out_count) {
  out_count = project_rgb48_span_to_bin_indices_internal(row, x0, x1 - x0, out_bins);
}

void scatter_bins(PaneVectorscope& pane, const uint32_t* bins, int count) {
  for (int i = 0; i < count; ++i) {
    ++pane.bins[static_cast<size_t>(bins[i])];
    ++pane.valid_total;
  }
}

void accumulate_bounds_scalar(const AVFrame& frame, const ConversionFit fit, int content_w, int content_h, const SampleBounds& bounds, PaneVectorscope& out) {
  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr) {
    return;
  }
  if (!pane_vectorscope_eligible(frame)) {
    return;
  }
  out.ensure_bins();
  for (int sy = bounds.y0; sy < bounds.y1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(sy) * frame.linesize[0]);
    for (int x = bounds.x0; x < bounds.x1; ++x) {
      if (!hdr_luminance_waveform::is_sampleable_canvas_pixel(fit, frame.width, frame.height, content_w, content_h, x, sy)) {
        continue;
      }
      const uint16_t* px = row + x * 3;
      const GridCoord grid = project_rgb48_table6(px[0], px[1], px[2]);
      ++out.bins[static_cast<size_t>(bin_index_from_grid(grid.cb, grid.cr))];
      ++out.valid_total;
    }
  }
}

void accumulate_row_range(const RowContext& ctx, int sy0, int sy1, PaneVectorscope& out) {
  out.ensure_bins();
  uint32_t batch[kProjectionBatch];
  int batch_len = 0;
  for (int sy = sy0; sy < sy1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(sy) * ctx.linesize);
    int x = ctx.bounds_x0;
    while (x < ctx.bounds_x1) {
      const int x_end = std::min(ctx.bounds_x1, x + kProjectionBatch);
      project_row_batch_to_bins(row, ctx, sy, x, x_end, batch, batch_len);
      scatter_bins(out, batch, batch_len);
      x = x_end;
    }
  }
}

void merge_pane_vectorscope(PaneVectorscope& into, const PaneVectorscope& part) {
  if (into.bins.size() != part.bins.size()) {
    return;
  }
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
    return std::max(1, std::min({force_row_workers, kMaxVectorscopeRowWorkers, sample_rows}));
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

void release_vectorscope_row_workers_tls() {
  VectorscopeWorkerSlot& slot = vectorscope_worker_slot();
  slot.pool.reset();
  slot.pool_size = 0;
}

std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& vectorscope_worker_partials() {
  thread_local std::array<PaneVectorscope, kMaxVectorscopeRowWorkers> partials{};
  return partials;
}

bool prepare_row_context(const AVFrame& frame, const SampleBounds& bounds, ConversionFit fit, int content_w, int content_h, RowContext& ctx_out) {
  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr) {
    return false;
  }
  if (!pane_vectorscope_eligible(frame)) {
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
  return true;
}

void accumulate_bounds_row_scan(const AVFrame& frame, ConversionFit fit, int content_w, int content_h, const SampleBounds& bounds, PaneVectorscope& out, int force_row_workers) {
  std::array<uint8_t, 4>& submitter_slots = vectorscope_dispatch_slots();
  submitter_slots.fill(0);
  RowContext ctx;
  if (!prepare_row_context(frame, bounds, fit, content_w, content_h, ctx)) {
    return;
  }
  out.ensure_bins();
  const int row_count = bounds.y1 - bounds.y0;
  const int sample_width = bounds.x1 - bounds.x0;
  const int worker_count = effective_vectorscope_row_workers(row_count, sample_width, force_row_workers);
  if (worker_count <= 1) {
    accumulate_row_range(ctx, bounds.y0, bounds.y1, out);
    return;
  }
  RowWorkers& workers = vectorscope_row_workers(worker_count);
  std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& partials = vectorscope_worker_partials();
  workers.run_static_indexed(row_count, [&](int start_row, int end_row, int worker_idx) {
    if (worker_idx < 0 || worker_idx >= worker_count) {
      return;
    }
    submitter_slots[static_cast<size_t>(worker_idx)] = 1;
    PaneVectorscope& local = partials[static_cast<size_t>(worker_idx)];
    local.valid_total = 0;
    if (local.bins_allocated()) {
      local.clear_bins();
    }
    const int sy0 = bounds.y0 + start_row;
    const int sy1 = bounds.y0 + end_row;
    accumulate_row_range(ctx, sy0, sy1, local);
  });
  for (int i = 0; i < worker_count; ++i) {
    merge_pane_vectorscope(out, partials[static_cast<size_t>(i)]);
  }
}

void reset_pane_for_frame(const AVFrame& frame, PaneVectorscope& out) {
  out.valid_total = 0;
  out.unavailable_reason.clear();
  if (out.bins_allocated()) {
    out.clear_bins();
  }
  if (!pane_vectorscope_eligible(frame)) {
    out.availability = PaneAvailability::Unsupported;
    out.unavailable_reason = unsupported_pane_reason(frame);
    return;
  }
  out.availability = PaneAvailability::Supported;
}

}  // namespace

namespace {
int clamp_grid_axis(const int v) {
  if (v < 0) {
    return 0;
  }
  if (v > kAxisBins - 1) {
    return kAxisBins - 1;
  }
  return v;
}

constexpr int64_t kTable6CbBias = 128LL * 18814LL * 65535LL;
constexpr int64_t kTable6CbDen = 18814LL * 65535LL;
constexpr int64_t kTable6CrBias = 128LL * 14746LL * 65535LL;
constexpr int64_t kTable6CrDen = 14746LL * 65535LL;

int round_half_away_from_zero_i64(const int64_t num, const int64_t den) {
  if (den == 0) {
    return 0;
  }
  if (num >= 0) {
    return static_cast<int>((num + den / 2) / den);
  }
  return static_cast<int>((num - den / 2) / den);
}

void table6_grid_from_rgb48(const uint16_t r, const uint16_t g, const uint16_t b, int& grid_cb, int& grid_cr) {
  const int64_t R = r;
  const int64_t G = g;
  const int64_t B = b;
  const int64_t Ym = 2627 * R + 6780 * G + 593 * B;
  const int64_t cb_num = kTable6CbBias + 256LL * (B * 10000LL - Ym);
  const int64_t cr_num = kTable6CrBias - 256LL * (R * 10000LL - Ym);
  grid_cb = clamp_grid_axis(round_half_away_from_zero_i64(cb_num, kTable6CbDen));
  grid_cr = clamp_grid_axis(round_half_away_from_zero_i64(cr_num, kTable6CrDen));
}
}  // namespace

void project_rgb48_batch_table6(const uint16_t* rs, const uint16_t* gs, const uint16_t* bs, const int count, uint32_t* out_bins) {
  const double kCbInvDen = 1.0 / static_cast<double>(kTable6CbDen);
  const double kCrInvDen = 1.0 / static_cast<double>(kTable6CrDen);
  const double kCbBias = static_cast<double>(kTable6CbBias);
  const double kCrBias = static_cast<double>(kTable6CrBias);
  double cb_q[kProjectionBatch];
  double cr_q[kProjectionBatch];
  for (int offset = 0; offset < count;) {
    const int chunk = std::min(count - offset, kProjectionBatch);
#pragma GCC ivdep
    for (int i = 0; i < chunk; ++i) {
      const double R = static_cast<double>(rs[offset + i]);
      const double G = static_cast<double>(gs[offset + i]);
      const double B = static_cast<double>(bs[offset + i]);
      const double Ym = 2627.0 * R + 6780.0 * G + 593.0 * B;
      const double cb_num = kCbBias + 256.0 * (B * 10000.0 - Ym);
      const double cr_num = kCrBias - 256.0 * (R * 10000.0 - Ym);
      cb_q[i] = cb_num * kCbInvDen;
      cr_q[i] = cr_num * kCrInvDen;
    }
#pragma GCC ivdep
    for (int i = 0; i < chunk; ++i) {
      const int grid_cb = clamp_grid_axis(static_cast<int>(std::llround(cb_q[i])));
      const int grid_cr = clamp_grid_axis(static_cast<int>(std::llround(cr_q[i])));
      out_bins[offset + i] = static_cast<uint32_t>(grid_cb + grid_cr * kAxisBins);
    }
    offset += chunk;
  }
}

void PaneVectorscope::ensure_bins() {
  if (bins.size() != static_cast<size_t>(kBinCount)) {
    bins.assign(static_cast<size_t>(kBinCount), 0);
  }
}

void PaneVectorscope::clear_bins() {
  if (bins.size() == static_cast<size_t>(kBinCount)) {
    std::fill(bins.begin(), bins.end(), 0ULL);
  }
}

GridCoord project_rgb48_table6(const uint16_t r, const uint16_t g, const uint16_t b) {
  uint32_t bin = 0;
  project_rgb48_batch_table6(&r, &g, &b, 1, &bin);
  GridCoord out;
  out.cb = static_cast<int>(bin % static_cast<uint32_t>(kAxisBins));
  out.cr = static_cast<int>(bin / static_cast<uint32_t>(kAxisBins));
  return out;
}

int bin_index_from_grid(const int cb, const int cr) { return cb + cr * kAxisBins; }

int grid_cr_to_plot_y(const int cr, const int plot_y, const int plot_h) {
  return plot_y + (cr * std::max(0, plot_h - 1)) / (kAxisBins - 1);
}

PanePlotGeometry pane_plot_geometry(const int pane_width, const int pane_height) {
  // BT.2020 F2 axis/target labels render in the SDL overlay header/footer; use the pane for the square plot only.
  constexpr int kEdgePad = 2;
  const int usable_w = std::max(1, pane_width - 2 * kEdgePad);
  const int usable_h = std::max(1, pane_height - 2 * kEdgePad);
  const int side = std::min(usable_w, usable_h);
  PanePlotGeometry plot;
  plot.plot_w = side;
  plot.plot_h = side;
  plot.plot_x = kEdgePad + (usable_w - side) / 2;
  plot.plot_y = kEdgePad + (usable_h - side) / 2;
  return plot;
}

int project_rgb48_span_to_bin_indices(const uint16_t* row, const int x0, const int count, uint32_t* out_bins) {
  for (int i = 0; i < count; ++i) {
    const uint16_t* px = row + (x0 + i) * 3;
    const GridCoord grid = project_rgb48_table6(px[0], px[1], px[2]);
    out_bins[i] = static_cast<uint32_t>(bin_index_from_grid(grid.cb, grid.cr));
  }
  return count;
}

bool pane_vectorscope_eligible(const AVFrame& frame) {
  return frame.format == AV_PIX_FMT_RGB48LE && frame.color_primaries == AVCOL_PRI_BT2020 && hdr_metadata::is_native_hdr_transfer(frame.color_trc);
}

std::string unsupported_pane_reason(const AVFrame& frame) {
  if (frame.format != AV_PIX_FMT_RGB48LE) {
    return "unsupported pixel format";
  }
  if (frame.color_primaries != AVCOL_PRI_BT2020) {
    if (frame.color_primaries == AVCOL_PRI_BT709 || hdr_color::is_bt601_primaries(frame.color_primaries)) {
      return "SDR primaries (needs BT.2020 PQ/HLG)";
    }
    return "unsupported primaries";
  }
  if (!hdr_metadata::is_native_hdr_transfer(frame.color_trc)) {
    if (hdr_color::is_sdr_comparison_transfer(frame.color_trc)) {
      return "SDR transfer (needs PQ/HLG)";
    }
    return "unsupported transfer";
  }
  return "unsupported source";
}

uint64_t pane_density_peak(const PaneVectorscope& pane) {
  if (pane.bins.size() != static_cast<size_t>(kBinCount)) {
    return 0;
  }
  uint64_t peak = 0;
  for (uint64_t c : pane.bins) {
    peak = std::max(peak, c);
  }
  return peak;
}

uint64_t shared_density_peak(const VectorscopeData& data) { return std::max(pane_density_peak(data.left), pane_density_peak(data.right)); }

int plot_bitmap_side_for_pane(const int drawable_w, const int drawable_h, const float header_h, const float footer_h) {
  const float plot_dst_w = std::max(1.0F, static_cast<float>(drawable_w) / 2.0F);
  const float plot_area_h = std::max(1.0F, static_cast<float>(drawable_h) - header_h - footer_h);
  return std::max(1, static_cast<int>(std::floor(std::min(plot_dst_w, plot_area_h))));
}

std::array<ReferenceMarker, 6> reference_markers_for_transfer(const AVColorTransferCharacteristic trc) {
  if (trc == AVCOL_TRC_ARIB_STD_B67) {
  // BT.2111-3 HLG 75% narrow main bars (Table 6 signal chroma, not appearance-matched PQ).
    return {{
        {101, 32, "R"},
        {59, 216, "G"},
        {224, 136, "B"},
        {155, 224, "C"},
        {197, 40, "M"},
        {32, 120, "Y"},
    }};
  }
  // BT.2111-3 PQ ~58% narrow (573/64) main bars.
  return {{
      {107, 54, "R"},
      {74, 196, "G"},
      {202, 134, "B"},
      {149, 202, "C"},
      {182, 60, "M"},
      {54, 122, "Y"},
  }};
}

void accumulate_pane_vectorscope_scalar_baseline(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h,
                                                 PaneVectorscope& out) {
  reset_pane_for_frame(frame, out);
  if (out.availability != PaneAvailability::Supported) {
    return;
  }
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  if (!bounds.valid) {
    out.availability = PaneAvailability::EmptyIntersection;
    return;
  }
  accumulate_bounds_scalar(frame, fit, content_w, content_h, bounds, out);
}

void accumulate_pane_vectorscope_serial_row_scan(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h,
                                                 PaneVectorscope& out) {
  reset_pane_for_frame(frame, out);
  if (out.availability != PaneAvailability::Supported) {
    return;
  }
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  if (!bounds.valid) {
    out.availability = PaneAvailability::EmptyIntersection;
    return;
  }
  accumulate_bounds_row_scan(frame, fit, content_w, content_h, bounds, out, 1);
}

void accumulate_pane_vectorscope_with_row_workers(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h,
                                                    PaneVectorscope& out, const int force_row_workers) {
  reset_pane_for_frame(frame, out);
  if (out.availability != PaneAvailability::Supported) {
    return;
  }
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  if (!bounds.valid) {
    out.availability = PaneAvailability::EmptyIntersection;
    return;
  }
  accumulate_bounds_row_scan(frame, fit, content_w, content_h, bounds, out, force_row_workers);
}

void accumulate_pane_vectorscope_optimized(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h,
                                           PaneVectorscope& out) {
  accumulate_pane_vectorscope_with_row_workers(frame, horizon, fit, content_w, content_h, out, 0);
}

const std::array<uint8_t, 4>& last_vectorscope_dispatch_slots() { return vectorscope_dispatch_slots(); }

void release_vectorscope_row_workers() { release_vectorscope_row_workers_tls(); }

void accumulate_pane_vectorscope(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, PaneVectorscope& out) {
  accumulate_pane_vectorscope_optimized(frame, horizon, fit, content_w, content_h, out);
}

void compute_vectorscope_data(const AVFrame& left, const AVFrame& right, const ConversionFit fit, const int left_content_w, const int left_content_h, const int right_content_w,
                                const int right_content_h, const int roi_x, const int roi_y, const int roi_w, const int roi_h, VectorscopeData& out) {
  const hdr_luminance_waveform::WaveformHorizon left_horizon = hdr_luminance_waveform::shared_waveform_horizon(left.width, left.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_vectorscope(left, left_horizon, fit, left_content_w, left_content_h, out.left);
  const hdr_luminance_waveform::WaveformHorizon right_horizon = hdr_luminance_waveform::shared_waveform_horizon(right.width, right.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_vectorscope(right, right_horizon, fit, right_content_w, right_content_h, out.right);
}

std::string build_window_title_suffix(const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc, const VectorscopeData& data) {
  const auto label = [&](const AVColorTransferCharacteristic trc, const PaneVectorscope& pane) {
    if (pane.availability == PaneAvailability::Unsupported) {
      return std::string("unavailable");
    }
    if (pane.availability == PaneAvailability::Supported && hdr_metadata::is_native_hdr_transfer(trc)) {
      return std::string(hdr_color::native_hdr_transfer_label(trc));
    }
    return std::string("—");
  };
  std::string left_label = label(left_trc, data.left);
  std::string right_label = label(right_trc, data.right);
  char buf[160];
  std::snprintf(buf, sizeof(buf), "L %s / R %s — L %llu px / R %llu px", left_label.c_str(), right_label.c_str(), static_cast<unsigned long long>(data.left.valid_total),
                static_cast<unsigned long long>(data.right.valid_total));
  return buf;
}

bool build_hstack_vectorscope_bitmap(const VectorscopeData& data, const int pane_width, const int pane_height, std::vector<uint8_t>& rgb, hdr_luminance_waveform::HstackLayout& layout_out,
                                     std::string& title_suffix_out, const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc) {
  layout_out = hdr_luminance_waveform::hstack_layout(pane_width, pane_height);
  rgb.assign(static_cast<size_t>(layout_out.out_width) * static_cast<size_t>(layout_out.out_height) * 3, 0);
  const uint64_t peak = std::max<uint64_t>(1, shared_density_peak(data));
  std::vector<uint8_t> pane_rgb;
  const AVColorTransferCharacteristic left_marker_trc =
      pane_renders_reference_overlay(data.left) && hdr_metadata::is_native_hdr_transfer(left_trc) ? left_trc : AVCOL_TRC_UNSPECIFIED;
  const AVColorTransferCharacteristic right_marker_trc =
      pane_renders_reference_overlay(data.right) && hdr_metadata::is_native_hdr_transfer(right_trc) ? right_trc : AVCOL_TRC_UNSPECIFIED;
  raster_vectorscope_pane(data.left, pane_width, pane_height, peak, pane_rgb, left_marker_trc);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.left_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3, static_cast<size_t>(pane_width) * 3);
  }
  raster_vectorscope_pane(data.right, pane_width, pane_height, peak, pane_rgb, right_marker_trc);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.right_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3, static_cast<size_t>(pane_width) * 3);
  }
  title_suffix_out = build_window_title_suffix(left_trc, right_trc, data);
  return true;
}

}  // namespace hdr_vectorscope