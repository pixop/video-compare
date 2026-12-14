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
using SampleBounds = hdr_luminance_scope_row::SampleBounds;

constexpr float kInv65535 = 1.0F / 65535.0F;
constexpr int kMaxVectorscopeRowWorkers = 4;
constexpr int kMinVectorscopeRowsForParallel = 128;
constexpr int kMinVectorscopePixelsForParallel = 512 * 512;
constexpr int kProjectionBatchSize = 128;

uint16_t bt2111_10bit_to_rgb48(const int value_10bit) {
  return static_cast<uint16_t>((std::max(0, std::min(1023, value_10bit)) * 65535 + 511) / 1023);
}

std::array<Bt2111BarTarget, 6> build_bt2111_bar_targets() {
  // ITU-R BT.2111 Table 2 (2020): 10-bit full-range BT.2020 100% bars (Y,Cb,Cr → RGB).
  static constexpr std::array<std::tuple<const char*, int, int, int>, 6> kBars{{
      {"R", 940, 64, 64},
      {"G", 64, 940, 64},
      {"B", 64, 64, 940},
      {"C", 64, 940, 940},
      {"M", 940, 64, 940},
      {"Y", 940, 940, 64},
  }};
  std::array<Bt2111BarTarget, 6> out{};
  for (size_t i = 0; i < kBars.size(); ++i) {
    const auto& bar = kBars[i];
    Bt2111BarTarget target;
    target.name = std::get<0>(bar);
    target.r = bt2111_10bit_to_rgb48(std::get<1>(bar));
    target.g = bt2111_10bit_to_rgb48(std::get<2>(bar));
    target.b = bt2111_10bit_to_rgb48(std::get<3>(bar));
    const float rf = target.r * kInv65535;
    const float gf = target.g * kInv65535;
    const float bf = target.b * kInv65535;
    bt2020_rgb_unit_to_cb_cr(rf, gf, bf, target.cb, target.cr);
    out[i] = target;
  }
  return out;
}

void set_pixel(std::vector<uint8_t>& rgb, const int width, const int height, const int x, const int y, const uint8_t r, const uint8_t g, const uint8_t b) {
  if (x < 0 || y < 0 || x >= width || y >= height) {
    return;
  }
  uint8_t* px = rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3;
  px[0] = r;
  px[1] = g;
  px[2] = b;
}

void draw_vline(std::vector<uint8_t>& rgb, const int width, const int height, const int x, const int y0, const int y1, const uint8_t r, const uint8_t g, const uint8_t b) {
  const int ya = std::max(0, y0);
  const int yb = std::min(height - 1, y1);
  for (int y = ya; y <= yb; ++y) {
    set_pixel(rgb, width, height, x, y, r, g, b);
  }
}

void draw_hline(std::vector<uint8_t>& rgb, const int width, const int height, const int x0, const int x1, const int y, const uint8_t r, const uint8_t g, const uint8_t b) {
  const int xa = std::max(0, x0);
  const int xb = std::min(width - 1, x1);
  for (int x = xa; x <= xb; ++x) {
    set_pixel(rgb, width, height, x, y, r, g, b);
  }
}

struct PanePlot {
  int plot_x{0};
  int plot_y{0};
  int plot_w{0};
  int plot_h{0};
};

void init_square_pane_plot(const int pane_width, const int pane_height, PanePlot& plot) {
  const int margin = kDefaultAxisLabelMargin;
  const int usable_w = std::max(1, pane_width - margin - 4);
  const int usable_h = std::max(1, pane_height - kPlotBottomLegend - kPlotTopMargin);
  const int side = std::min(usable_w, usable_h);
  plot.plot_w = side;
  plot.plot_h = side;
  plot.plot_x = margin + (usable_w - side) / 2;
  plot.plot_y = kPlotTopMargin + (usable_h - side) / 2;
}

int axis_value_to_plot_x(const float axis_value, const PanePlot& plot) {
  const float t = (axis_value - kAxisMin) / (kAxisMax - kAxisMin);
  return plot.plot_x + static_cast<int>(std::lround(t * static_cast<float>(plot.plot_w - 1)));
}

int axis_value_to_plot_y_display(const float cr_value, const PanePlot& plot) {
  const float t = (cr_value - kAxisMin) / (kAxisMax - kAxisMin);
  const int row = static_cast<int>(std::lround(t * static_cast<float>(plot.plot_h - 1)));
  return plot.plot_y + (plot.plot_h - 1) - row;
}

void draw_axes_graticule(std::vector<uint8_t>& rgb, const int pane_width, const int pane_height, const PanePlot& plot) {
  const int cx = axis_value_to_plot_x(0.0F, plot);
  const int cy = axis_value_to_plot_y_display(0.0F, plot);
  draw_vline(rgb, pane_width, pane_height, cx, plot.plot_y, plot.plot_y + plot.plot_h - 1, 50, 50, 50);
  draw_hline(rgb, pane_width, pane_height, plot.plot_x, plot.plot_x + plot.plot_w - 1, cy, 50, 50, 50);
  draw_hline(rgb, pane_width, pane_height, plot.plot_x - kAxisTickWidth, plot.plot_x - 1, cy, 120, 120, 120);
  draw_vline(rgb, pane_width, pane_height, cx, plot.plot_y + plot.plot_h - 1, plot.plot_y + plot.plot_h - 1 + kAxisTickWidth - 1, 120, 120, 120);
}

void draw_bar_targets(std::vector<uint8_t>& rgb, const int pane_width, const int pane_height, const PanePlot& plot, const PanePlotTransfer transfer) {
  const auto& bars = (transfer == PanePlotTransfer::NativeHlg) ? bt2111_chromatic_bar_targets_hlg() : bt2111_chromatic_bar_targets_pq();
  for (const Bt2111BarTarget& bar : bars) {
    const int x = axis_value_to_plot_x(bar.cb, plot);
    const int y = axis_value_to_plot_y_display(bar.cr, plot);
    for (int dy = -2; dy <= 2; ++dy) {
      for (int dx = -2; dx <= 2; ++dx) {
        if (dx * dx + dy * dy <= 5) {
          set_pixel(rgb, pane_width, pane_height, x + dx, y + dy, 220, 180, 60);
        }
      }
    }
  }
}

float log_intensity(const uint64_t count, const uint64_t max_count) {
  if (count == 0 || max_count == 0) {
    return 0.0F;
  }
  const double numer = std::log1p(static_cast<double>(count));
  const double denom = std::log1p(static_cast<double>(max_count));
  return (denom > 0.0) ? static_cast<float>(numer / denom) : 0.0F;
}

void raster_vectorscope_pane(const PaneVectorscope& pane, const int pane_width, const int pane_height, const uint64_t density_scale_max, std::vector<uint8_t>& rgb) {
  rgb.assign(static_cast<size_t>(pane_width) * static_cast<size_t>(pane_height) * 3, 0);
  PanePlot plot;
  init_square_pane_plot(pane_width, pane_height, plot);
  draw_axes_graticule(rgb, pane_width, pane_height, plot);

  if (pane.status == PaneStatus::Unavailable) {
    const int msg_y = plot.plot_y + plot.plot_h / 2;
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_w - 8, msg_y, 120, 80, 80);
    return;
  }
  if (pane.valid_total == 0) {
    const int msg_y = plot.plot_y + plot.plot_h / 2;
    draw_hline(rgb, pane_width, pane_height, plot.plot_x + 8, plot.plot_x + plot.plot_w - 8, msg_y, 80, 80, 80);
    return;
  }

  draw_bar_targets(rgb, pane_width, pane_height, plot, pane.plot_transfer);

  for (int cr_bin = 0; cr_bin < kGridSize; ++cr_bin) {
    for (int cb_bin = 0; cb_bin < kGridSize; ++cb_bin) {
      const uint64_t count = pane.bins[static_cast<size_t>(cb_bin + cr_bin * kGridSize)];
      if (count == 0) {
        continue;
      }
      const float intensity = log_intensity(count, density_scale_max);
      const uint8_t v = static_cast<uint8_t>(std::lround(intensity * 220.0F));
      const float cb_val = kAxisMin + (static_cast<float>(cb_bin) / static_cast<float>(kGridSize - 1)) * (kAxisMax - kAxisMin);
      const float cr_val = kAxisMin + (static_cast<float>(cr_bin) / static_cast<float>(kGridSize - 1)) * (kAxisMax - kAxisMin);
      const int x = axis_value_to_plot_x(cb_val, plot);
      const int y = axis_value_to_plot_y_display(cr_val, plot);
      set_pixel(rgb, pane_width, pane_height, x, y, 0, static_cast<uint8_t>(std::min(255, v + 40)), static_cast<uint8_t>(std::min(255, v + 80)));
    }
  }
}

enum class PaneAccumMode {
  NativeDirect,
  SdrDerivedPq,
};

PaneAccumMode pane_accum_mode(const PaneVectorscope& pane) {
  if (pane.status != PaneStatus::Ok) {
    return PaneAccumMode::NativeDirect;
  }
  if (pane.plot_transfer == PanePlotTransfer::SdrDerivedPq) {
    return PaneAccumMode::SdrDerivedPq;
  }
  return PaneAccumMode::NativeDirect;
}

// Portable RGB→bin projection (vectorization target). No heap, no atomics.
inline int quantize_cb_cr_axis_to_bin_local(const float axis_value) {
  const float t = (axis_value - kAxisMin) / (kAxisMax - kAxisMin) * static_cast<float>(kGridSize - 1);
  int bin = static_cast<int>(__builtin_lroundf(t));
  if (bin < 0) {
    bin = 0;
  } else if (bin >= kGridSize) {
    bin = kGridSize - 1;
  }
  return bin;
}

inline int project_rgb_unit_to_flat_index_value(const float rf, const float gf, const float bf) {
  const float y = hdr_color::kBt2020LumaCoeffR * rf + hdr_color::kBt2020LumaCoeffG * gf + hdr_color::kBt2020LumaCoeffB * bf;
  const float cb = (bf - y) / kCbScale;
  const float cr = (rf - y) / kCrScale;
  return quantize_cb_cr_axis_to_bin_local(cb) + quantize_cb_cr_axis_to_bin_local(cr) * kGridSize;
}

inline void project_rgb_unit_to_flat_index(const float rf, const float gf, const float bf, int& index_out) {
  index_out = project_rgb_unit_to_flat_index_value(rf, gf, bf);
}

inline void project_rgb48_native(const uint16_t r, const uint16_t g, const uint16_t b, int& index_out) {
  index_out = project_rgb_unit_to_flat_index_value(static_cast<float>(r) * kInv65535, static_cast<float>(g) * kInv65535, static_cast<float>(b) * kInv65535);
}

// Not inlined: isolated from the scatter inner loop so GCC can vectorize the RGB→bin projection batch.
void project_rgb48_native_indices_batch(const uint16_t* pixel, const int count, int* indices_out) {
  for (int i = 0; i < count; ++i) {
    const uint16_t* px = pixel + i * 3;
    indices_out[i] = project_rgb_unit_to_flat_index_value(static_cast<float>(px[0]) * kInv65535, static_cast<float>(px[1]) * kInv65535, static_cast<float>(px[2]) * kInv65535);
  }
}

inline void project_rgb48_sdr_derived(const uint16_t r, const uint16_t g, const uint16_t b, const AVColorTransferCharacteristic trc, const float sdr_white_nits, const AVColorPrimaries primaries,
                                      int& index_out) {
  const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(r, g, b, trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, primaries);
  const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
  project_rgb48_native(pq[0], pq[1], pq[2], index_out);
}

void increment_bins_scalar(PaneVectorscope& out, const int index) {
  ++out.bins[static_cast<size_t>(index)];
  ++out.valid_total;
}

void accumulate_bounds_scalar(const AVFrame& frame, const ConversionFit fit, const int content_w, const int content_h, const PaneVectorscope& qual, const float sdr_white_nits, const SampleBounds& bounds,
                              PaneVectorscope& out) {
  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr || qual.status != PaneStatus::Ok) {
    return;
  }
  const PaneAccumMode mode = pane_accum_mode(qual);
  for (int sy = bounds.y0; sy < bounds.y1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(sy) * frame.linesize[0]);
    for (int x = bounds.x0; x < bounds.x1; ++x) {
      if (!is_sampleable_canvas_pixel(fit, frame.width, frame.height, content_w, content_h, x, sy)) {
        continue;
      }
      const uint16_t* pixel = row + x * 3;
      int index = 0;
      if (mode == PaneAccumMode::SdrDerivedPq) {
        project_rgb48_sdr_derived(pixel[0], pixel[1], pixel[2], frame.color_trc, sdr_white_nits, frame.color_primaries, index);
      } else {
        project_rgb48_native(pixel[0], pixel[1], pixel[2], index);
      }
      increment_bins_scalar(out, index);
    }
  }
}

struct RowAccumContext {
  const uint8_t* base{nullptr};
  int linesize{0};
  int bounds_x0{0};
  int bounds_x1{0};
  ConversionFit fit{ConversionFit::Stretch};
  int frame_w{0};
  int frame_h{0};
  int content_w{0};
  int content_h{0};
  PaneAccumMode mode{PaneAccumMode::NativeDirect};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
  AVColorPrimaries primaries{AVCOL_PRI_UNSPECIFIED};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
};

void accumulate_row_range(const RowAccumContext& ctx, const int sy0, const int sy1, PaneVectorscope& out) {
  for (int sy = sy0; sy < sy1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(sy) * ctx.linesize);
    if (ctx.mode == PaneAccumMode::SdrDerivedPq) {
      for (int x = ctx.bounds_x0; x < ctx.bounds_x1; ++x) {
        if (!is_sampleable_canvas_pixel(ctx.fit, ctx.frame_w, ctx.frame_h, ctx.content_w, ctx.content_h, x, sy)) {
          continue;
        }
        const uint16_t* pixel = row + x * 3;
        int index = 0;
        project_rgb48_sdr_derived(pixel[0], pixel[1], pixel[2], ctx.trc, ctx.sdr_white_nits, ctx.primaries, index);
        increment_bins_scalar(out, index);
      }
    } else {
      // sample_bounds_for_horizon already intersects native-fit content; inner pixels are sampleable.
      alignas(32) int indices[kProjectionBatchSize];
      for (int x = ctx.bounds_x0; x < ctx.bounds_x1; x += kProjectionBatchSize) {
        const int batch = std::min(kProjectionBatchSize, ctx.bounds_x1 - x);
        project_rgb48_native_indices_batch(row + x * 3, batch, indices);
        for (int i = 0; i < batch; ++i) {
          increment_bins_scalar(out, indices[i]);
        }
      }
    }
  }
}

void merge_pane_vectorscope(PaneVectorscope& into, const PaneVectorscope& part) {
  for (size_t i = 0; i < into.bins.size(); ++i) {
    into.bins[i] += part.bins[i];
  }
  into.valid_total += part.valid_total;
}

int effective_vectorscope_row_workers(const int sample_rows, const int sample_width, const int force_row_workers) {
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

RowWorkers& vectorscope_row_workers(const int worker_count) {
  VectorscopeWorkerSlot& slot = vectorscope_worker_slot();
  if (!slot.pool || slot.pool_size != worker_count) {
    slot.pool = std::make_unique<RowWorkers>(worker_count);
    slot.pool_size = worker_count;
  }
  return *slot.pool;
}

std::array<uint8_t, 4>& vectorscope_dispatch_slots() {
  thread_local std::array<uint8_t, 4> slots{};
  return slots;
}

std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& vectorscope_worker_partials() {
  thread_local std::array<PaneVectorscope, kMaxVectorscopeRowWorkers> partials{};
  return partials;
}

std::string pane_display_label(const PaneVectorscope& pane) {
  if (pane.status == PaneStatus::Unavailable) {
    return pane.unavailable_reason;
  }
  if (pane.plot_transfer == PanePlotTransfer::SdrDerivedPq) {
  const char* src = hdr_color::native_hdr_transfer_label(pane.source_trc);
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s SDR → BT.2020 PQ signal", src);
    return buf;
  }
  if (pane.plot_transfer == PanePlotTransfer::NativeHlg) {
    return "BT.2020 HLG signal";
  }
  return "BT.2020 PQ signal";
}

}  // namespace

void bt2020_rgb_unit_to_cb_cr(const float r_unit, const float g_unit, const float b_unit, float& cb_out, float& cr_out) {
  const float y = hdr_color::kBt2020LumaCoeffR * r_unit + hdr_color::kBt2020LumaCoeffG * g_unit + hdr_color::kBt2020LumaCoeffB * b_unit;
  cb_out = (b_unit - y) / kCbScale;
  cr_out = (r_unit - y) / kCrScale;
}

int quantize_cb_cr_axis_to_bin(const float axis_value) {
  const float t = (axis_value - kAxisMin) / (kAxisMax - kAxisMin) * static_cast<float>(kGridSize - 1);
  int bin = static_cast<int>(__builtin_lroundf(t));
  if (bin < 0) {
    bin = 0;
  } else if (bin >= kGridSize) {
    bin = kGridSize - 1;
  }
  return bin;
}

int cb_cr_bins_to_flat_index(const int cb_bin, const int cr_bin) { return cb_bin + cr_bin * kGridSize; }

int flat_index_from_rgb48(const uint16_t r, const uint16_t g, const uint16_t b) {
  int index = 0;
  project_rgb48_native(r, g, b, index);
  return index;
}

const std::array<Bt2111BarTarget, 6>& bt2111_chromatic_bar_targets_pq() {
  static const std::array<Bt2111BarTarget, 6> targets = build_bt2111_bar_targets();
  return targets;
}

const std::array<Bt2111BarTarget, 6>& bt2111_chromatic_bar_targets_hlg() {
  // Same BT.2111 Table 2 RGB codes; pane label distinguishes plotted transfer.
  return bt2111_chromatic_bar_targets_pq();
}

uint64_t shared_density_scale_max(const VectorscopeData& data) {
  uint64_t peak = 0;
  for (const PaneVectorscope* pane : {&data.left, &data.right}) {
    if (pane->status != PaneStatus::Ok || pane->valid_total == 0) {
      continue;
    }
    for (uint64_t c : pane->bins) {
      peak = std::max(peak, c);
    }
  }
  return peak;
}

void qualify_pane(const AVFrame& frame, PaneVectorscope& pane_out) {
  pane_out = PaneVectorscope{};
  pane_out.source_trc = frame.color_trc;
  pane_out.source_primaries = frame.color_primaries;
  if (frame.color_trc == AVCOL_TRC_SMPTE2084) {
    pane_out.status = PaneStatus::Ok;
    pane_out.plot_transfer = PanePlotTransfer::NativePq;
  } else if (frame.color_trc == AVCOL_TRC_ARIB_STD_B67) {
    pane_out.status = PaneStatus::Ok;
    pane_out.plot_transfer = PanePlotTransfer::NativeHlg;
  } else if (hdr_color::is_sdr_comparison_transfer(frame.color_trc) && hdr_color::is_bt601_primaries(frame.color_primaries)) {
    pane_out.status = PaneStatus::Unavailable;
    pane_out.unavailable_reason = "BT.601 primaries unsupported";
  } else if (hdr_color::is_sdr_comparison_transfer(frame.color_trc)) {
    pane_out.status = PaneStatus::Ok;
    pane_out.plot_transfer = PanePlotTransfer::SdrDerivedPq;
  } else {
    pane_out.status = PaneStatus::Unavailable;
    pane_out.unavailable_reason = "unsupported color metadata";
  }
  pane_out.pane_label = pane_display_label(pane_out);
}

void accumulate_bounds_row_scan(const AVFrame& frame, const ConversionFit fit, const int content_w, const int content_h, const PaneVectorscope& qual, const float sdr_white_nits,
                                const SampleBounds& bounds, PaneVectorscope& out, const int force_row_workers) {
  std::array<uint8_t, 4>& submitter_slots = vectorscope_dispatch_slots();
  submitter_slots.fill(0);
  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr || qual.status != PaneStatus::Ok) {
    return;
  }
  RowAccumContext ctx;
  ctx.base = frame.data[0];
  ctx.linesize = frame.linesize[0];
  ctx.bounds_x0 = bounds.x0;
  ctx.bounds_x1 = bounds.x1;
  ctx.fit = fit;
  ctx.frame_w = frame.width;
  ctx.frame_h = frame.height;
  ctx.content_w = content_w;
  ctx.content_h = content_h;
  ctx.mode = pane_accum_mode(qual);
  ctx.trc = frame.color_trc;
  ctx.primaries = frame.color_primaries;
  ctx.sdr_white_nits = sdr_white_nits;

  const int row_count = bounds.y1 - bounds.y0;
  const int sample_width = bounds.x1 - bounds.x0;
  const int worker_count = effective_vectorscope_row_workers(row_count, sample_width, force_row_workers);
  if (worker_count <= 1) {
    accumulate_row_range(ctx, bounds.y0, bounds.y1, out);
    return;
  }
  RowWorkers& workers = vectorscope_row_workers(worker_count);
  std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& partials = vectorscope_worker_partials();
  for (int i = 0; i < worker_count; ++i) {
    partials[static_cast<size_t>(i)] = PaneVectorscope{};
    partials[static_cast<size_t>(i)].status = PaneStatus::Ok;
    partials[static_cast<size_t>(i)].plot_transfer = qual.plot_transfer;
  }
  workers.run_static_indexed(row_count, [&](const int start_row, const int end_row, const int worker_idx) {
    if (worker_idx < 0 || worker_idx >= worker_count) {
      return;
    }
    submitter_slots[static_cast<size_t>(worker_idx)] = 1;
    PaneVectorscope& local = partials[static_cast<size_t>(worker_idx)];
    const int sy0 = bounds.y0 + start_row;
    const int sy1 = bounds.y0 + end_row;
    accumulate_row_range(ctx, sy0, sy1, local);
  });
  for (int i = 0; i < worker_count; ++i) {
    merge_pane_vectorscope(out, partials[static_cast<size_t>(i)]);
  }
}

void accumulate_pane_vectorscope_scalar_baseline(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, PaneVectorscope& out,
                                                   const float sdr_white_nits) {
  PaneVectorscope qual;
  qualify_pane(frame, qual);
  out = qual;
  out.bins = {};
  out.valid_total = 0;
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds_scalar(frame, fit, content_w, content_h, qual, sdr_white_nits, bounds, out);
}

void accumulate_pane_vectorscope_with_row_workers(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, PaneVectorscope& out,
                                                  const int force_row_workers, const float sdr_white_nits) {
  PaneVectorscope qual;
  qualify_pane(frame, qual);
  out = qual;
  out.bins = {};
  out.valid_total = 0;
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds_row_scan(frame, fit, content_w, content_h, qual, sdr_white_nits, bounds, out, force_row_workers);
}

void accumulate_pane_vectorscope_optimized(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, PaneVectorscope& out,
                                           const float sdr_white_nits) {
  accumulate_pane_vectorscope_with_row_workers(frame, horizon, fit, content_w, content_h, out, 0, sdr_white_nits);
}

const std::array<uint8_t, 4>& last_vectorscope_dispatch_slots() { return vectorscope_dispatch_slots(); }

void release_vectorscope_row_workers() {
  VectorscopeWorkerSlot& slot = vectorscope_worker_slot();
  slot.pool.reset();
  slot.pool_size = 0;
}

void compute_vectorscope_data(const AVFrame& left, const AVFrame& right, const ConversionFit fit, const int left_content_w, const int left_content_h, const int right_content_w, const int right_content_h,
                              const int roi_x, const int roi_y, const int roi_w, const int roi_h, VectorscopeData& out, const float sdr_white_nits) {
  out = {};
  const WaveformHorizon horizon = shared_waveform_horizon(left.width, left.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_vectorscope_optimized(left, horizon, fit, left_content_w, left_content_h, out.left, sdr_white_nits);
  const WaveformHorizon right_horizon = shared_waveform_horizon(right.width, right.height, roi_x, roi_y, roi_w, roi_h);
  accumulate_pane_vectorscope_optimized(right, right_horizon, fit, right_content_w, right_content_h, out.right, sdr_white_nits);
}

std::string build_window_title_suffix(const VectorscopeData& data) {
  char buf[160];
  std::snprintf(buf, sizeof(buf), "L: %s (%llu px) / R: %s (%llu px)", data.left.pane_label.c_str(), static_cast<unsigned long long>(data.left.valid_total), data.right.pane_label.c_str(),
                static_cast<unsigned long long>(data.right.valid_total));
  return buf;
}

bool build_hstack_vectorscope_bitmap(const VectorscopeData& data, const int pane_width, const int pane_height, std::vector<uint8_t>& rgb, HstackLayout& layout_out, std::string& title_suffix_out) {
  layout_out = hstack_layout(pane_width, pane_height);
  rgb.assign(static_cast<size_t>(layout_out.out_width) * static_cast<size_t>(layout_out.out_height) * 3, 0);
  const uint64_t scale_max = shared_density_scale_max(data);
  std::vector<uint8_t> pane_rgb;
  raster_vectorscope_pane(data.left, pane_width, pane_height, scale_max, pane_rgb);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.left_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3, static_cast<size_t>(pane_width) * 3);
  }
  raster_vectorscope_pane(data.right, pane_width, pane_height, scale_max, pane_rgb);
  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * layout_out.out_width + layout_out.right_pane_x) * 3, pane_rgb.data() + static_cast<size_t>(y) * pane_width * 3, static_cast<size_t>(pane_width) * 3);
  }
  title_suffix_out = build_window_title_suffix(data);
  return true;
}

}  // namespace hdr_vectorscope