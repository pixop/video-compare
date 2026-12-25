#include "hdr_luminance_waveform.h"
#include "hdr_luminance_waveform_slice.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_color.h"
#include "hdr_metadata.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace hdr_luminance_waveform {

int pq_spaced_plot_y_impl(float nits, int plot_y, int plot_h, float pq_scale = 1.0F);

namespace {

constexpr int kMaxDistributionRows = 540;

struct IsectRect {
  int x, y, w, h;
};

IsectRect intersect_rects(const IsectRect& a, const IsectRect& b) {
  const int x0 = std::max(a.x, b.x);
  const int y0 = std::max(a.y, b.y);
  const int x1 = std::min(a.x + a.w, b.x + b.w);
  const int y1 = std::min(a.y + a.h, b.y + b.h);
  if (x1 <= x0 || y1 <= y0) {
    return {0, 0, 0, 0};
  }
  return {x0, y0, x1 - x0, y1 - y0};
}

using SampleBounds = hdr_luminance_scope_row::SampleBounds;

struct PqPlotYLut {
  int plot_y{0};
  int plot_h{0};
  int max_nits{0};
  float pq_scale{1.0F};
  // Positive binary32 values sort by exponent and fraction. Cache a plot row
  // only when the whole bucket maps to it, including at the shadow end of PQ.
  static_assert(sizeof(float) == sizeof(uint32_t) && std::numeric_limits<float>::is_iec559, "binary32 required");
  static constexpr int kShift = 23 - 8;
  std::vector<int> plot_row;

  static uint32_t index(float nits) {
    uint32_t bits;
    std::memcpy(&bits, &nits, sizeof(bits));
    return bits >> kShift;
  }

  void ensure(const int py, const int ph, const int limit = hdr_scope::kMaxNits) {
    if (py == plot_y && ph == plot_h && limit == max_nits) {
      return;
    }
    plot_y = py;
    plot_h = ph;
    max_nits = limit;
    pq_scale = 1.0F / hdr_color::linear_nits_to_pq_signal(static_cast<float>(limit));
    plot_row.resize(index(static_cast<float>(limit)) + 1);
    int upper = py;
    for (size_t i = plot_row.size(); i-- > 0;) {
      const auto bits = static_cast<uint32_t>(i) << kShift;
      float nits;
      std::memcpy(&nits, &bits, sizeof(nits));
      const int lower = pq_spaced_plot_y_impl(nits, py, ph, pq_scale);
      plot_row[i] = lower == upper ? lower : -1;
      upper = lower;
    }
  }

  int lookup(const float nits) const {
    const auto key = index(nits);
    if (key >= plot_row.size()) {
      return nits > 0.0F ? plot_y : plot_y + plot_h - 1;
    }
    const int row = plot_row[key];
    return row >= 0 ? row : pq_spaced_plot_y_impl(nits, plot_y, plot_h, pq_scale);
  }
};

void set_pixel(std::vector<uint8_t>& rgb, const int width, const int height, const int x, const int y, const uint8_t r, const uint8_t g, const uint8_t b) {
  if (x < 0 || y < 0 || x >= width || y >= height) {
    return;
  }
  uint8_t* px = rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3;
  px[0] = r;
  px[1] = g;
  px[2] = b;
}

void draw_hline(std::vector<uint8_t>& rgb, const int width, const int height, const int x0, const int x1, const int y, const uint8_t r, const uint8_t g, const uint8_t b) {
  const int xa = std::max(0, x0);
  const int xb = std::min(width - 1, x1);
  for (int x = xa; x <= xb; ++x) {
    set_pixel(rgb, width, height, x, y, r, g, b);
  }
}

void draw_graticule(std::vector<uint8_t>& rgb, const int width, const int height, const PqPlotYLut& lut) {
  draw_hline(rgb, width, height, 0, width - 1, 0, 60, 60, 60);
  for (const auto& tick : kAxisTicks) {
    if (tick.nits < lut.max_nits) {
      const uint8_t level = reference_tick(tick.nits) ? 64 : 38;
      draw_hline(rgb, width, height, 0, width - 1, lut.lookup(tick.nits), level, level, level);
    }
  }
}

float hlg_scene_luminance_to_nits(const float y_scene) {
  const float y_pos = std::max(y_scene, 0.0F);
  const float gain = hdr_color::kHlgReferencePeakNits * std::pow(y_pos, hdr_color::kHlgSystemGamma - 1.0F);
  return gain * y_scene;
}

void build_rel_x_to_plot_ox(const WaveformHorizon& horizon, const int plot_w, const int plot_x, std::vector<uint16_t>& rel_x_to_ox) {
  rel_x_to_ox.resize(static_cast<size_t>(std::max(0, horizon.w)));
  for (int rel = 0; rel < horizon.w; ++rel) {
    const int sx = horizon.x + rel;
    const int bin = canvas_x_to_plot_column(sx, horizon, plot_w);
    rel_x_to_ox[static_cast<size_t>(rel)] = static_cast<uint16_t>(plot_x + bin);
  }
}

struct PeakScanSlice {
  std::vector<float> column_peak;
  // HLG maxima stay in scene-linear units until all rows have been scanned.
  float peak_luminance{0.0F};
};

struct PeakScanContext {
  const uint8_t* base{nullptr};
  int linesize{0};
  int bounds_x0{0};
  int bounds_x1{0};
  int horizon_x{0};
  const std::vector<uint16_t>* rel_x_to_ox{nullptr};
  int plot_x{0};
  int plot_w{0};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
  const float* rgb_lut{nullptr};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  AVColorPrimaries primaries{AVCOL_PRI_UNSPECIFIED};
};

constexpr int kHlgLuminanceBatchSize = 128;

void hlg_scene_luminance_batch(const float* lut, const uint16_t* pixel, const int count, float* luminance) {
  alignas(32) float r[kHlgLuminanceBatchSize], g[kHlgLuminanceBatchSize], b[kHlgLuminanceBatchSize];
  for (int i = 0; i < count; ++i, pixel += 3) {
    r[i] = lut[pixel[0]];
    g[i] = lut[pixel[1]];
    b[i] = lut[pixel[2]];
  }
  // Separate the table gathers from the BT.2020 dot product so the latter vectorizes.
  for (int i = 0; i < count; ++i) {
    luminance[i] = hdr_color::kBt2020LumaCoeffR * r[i] + hdr_color::kBt2020LumaCoeffG * g[i] + hdr_color::kBt2020LumaCoeffB * b[i];
  }
}

enum class LuminancePass { Peak, Trace };

template <LuminancePass pass, typename Visit>
void visit_row_luminance(const PeakScanContext& ctx, const int row_y, const Visit& visit) {
  const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(row_y) * ctx.linesize);
  if (ctx.trc == AVCOL_TRC_ARIB_STD_B67) {
    alignas(32) float luminance[kHlgLuminanceBatchSize];
    for (int x = ctx.bounds_x0; x < ctx.bounds_x1; x += kHlgLuminanceBatchSize) {
      const int count = std::min(kHlgLuminanceBatchSize, ctx.bounds_x1 - x);
      hlg_scene_luminance_batch(ctx.rgb_lut, row + x * 3, count, luminance);
      if (pass == LuminancePass::Trace) {
        for (int i = 0; i < count; ++i) {
          luminance[i] = hlg_scene_luminance_to_nits(luminance[i]);
        }
      }
      for (int i = 0; i < count; ++i) {
        visit(x + i, luminance[i]);
      }
    }
  } else if (ctx.rgb_lut) {
    const float* lut = ctx.rgb_lut;  // PQ, already display-linear nits.
    for (int x = ctx.bounds_x0; x < ctx.bounds_x1; ++x) {
      const uint16_t* pixel = row + x * 3;
      visit(x, hdr_color::bt2020_photometric_luminance_nits(lut[pixel[0]], lut[pixel[1]], lut[pixel[2]]));
    }
  } else {
    for (int x = ctx.bounds_x0; x < ctx.bounds_x1; ++x) {
      const uint16_t* pixel = row + x * 3;
      const auto photometry = hdr_color::hdr_rgb48_pixel_photometry(pixel[0], pixel[1], pixel[2], ctx.trc, hdr_color::kHlgReferencePeakNits, ctx.sdr_white_nits, ctx.primaries);
      visit(x, photometry.y_bt2020_nits);
    }
  }
}

void peak_scan_row_range(const PeakScanContext& ctx, const int sy0, const int sy1, PeakScanSlice& slice_out) {
  for (int sy = sy0; sy < sy1; ++sy) {
    visit_row_luminance<LuminancePass::Peak>(ctx, sy, [&](const int sx, const float luminance) {
      slice_out.peak_luminance = std::max(slice_out.peak_luminance, luminance);
      const int ox = (*ctx.rel_x_to_ox)[static_cast<size_t>(sx - ctx.horizon_x)];
      const int bin = ox - ctx.plot_x;
      if (bin >= 0 && bin < ctx.plot_w) {
        slice_out.column_peak[static_cast<size_t>(bin)] = std::max(slice_out.column_peak[static_cast<size_t>(bin)], luminance);
      }
    });
  }
}

struct WaveformWorkerSlot {
  std::unique_ptr<RowWorkers> pool;
  int pool_size{0};
};

WaveformWorkerSlot& waveform_worker_slot() {
  thread_local WaveformWorkerSlot slot;
  return slot;
}

RowWorkers& waveform_row_workers(const int slice_count) {
  WaveformWorkerSlot& slot = waveform_worker_slot();
  if (!slot.pool || slot.pool_size != slice_count) {
    slot.pool = std::make_unique<RowWorkers>(slice_count);
    slot.pool_size = slice_count;
  }
  return *slot.pool;
}

void release_waveform_row_workers_tls() {
  WaveformWorkerSlot& slot = waveform_worker_slot();
  slot.pool.reset();
  slot.pool_size = 0;
}

void merge_peak_slices(const std::vector<PeakScanSlice>& slices, PeakScanSlice& merged) {
  for (const PeakScanSlice& slice : slices) {
    merged.peak_luminance = std::max(merged.peak_luminance, slice.peak_luminance);
    for (size_t bin = 0; bin < merged.column_peak.size(); ++bin) {
      merged.column_peak[bin] = std::max(merged.column_peak[bin], slice.column_peak[bin]);
    }
  }
}

void draw_distribution_trace_rows(const PeakScanContext& ctx, const int bounds_y0, const int bounds_y1, const int dist_stride, const PqPlotYLut& plot_y_lut, const int pane_width, const int pane_height,
                                  std::vector<uint8_t>& rgb, const float intensity) {
  const auto red = static_cast<uint8_t>(std::lround(140 * intensity));
  const auto green = static_cast<uint8_t>(std::lround(184 * intensity));
  const auto blue = static_cast<uint8_t>(std::lround(235 * intensity));
  for (int sy = bounds_y0; sy < bounds_y1; sy += dist_stride) {
    visit_row_luminance<LuminancePass::Trace>(ctx, sy, [&](const int sx, const float y_nits) {
      const int ox = (*ctx.rel_x_to_ox)[static_cast<size_t>(sx - ctx.horizon_x)];
      const int py = plot_y_lut.lookup(y_nits);
      set_pixel(rgb, pane_width, pane_height, ox, py, red, green, blue);
    });
  }
}

}  // namespace

void release_waveform_row_workers() { release_waveform_row_workers_tls(); }

int pq_spaced_plot_y_impl(const float nits, const int plot_y, const int plot_h, const float pq_scale) {
  if (plot_h <= 0) {
    return plot_y;
  }
  const float clamped = std::max(0.0F, std::min(nits, kFixedAxisMaxNits));
  const float pq = std::min(1.0F, hdr_color::linear_nits_to_pq_signal(clamped) * pq_scale);
  return plot_y + static_cast<int>(std::lround((1.0F - pq) * static_cast<float>(plot_h - 1)));
}

float absolute_y_nits_from_rgb48(const uint16_t r, const uint16_t g, const uint16_t b, const AVColorTransferCharacteristic trc, const float sdr_white_nits) {
  if (const float* lut = hdr_color::hdr_rgb48_linearization_lut(trc)) {
    const float y = hdr_color::bt2020_photometric_luminance_nits(lut[r], lut[g], lut[b]);
    return trc == AVCOL_TRC_ARIB_STD_B67 ? hlg_scene_luminance_to_nits(y) : y;
  }
  return hdr_color::hdr_rgb48_pixel_photometry(r, g, b, trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits).y_bt2020_nits;
}

WaveformHorizon shared_waveform_horizon(const int frame_w, const int frame_h, const int roi_x, const int roi_y, const int roi_w, const int roi_h) {
  WaveformHorizon horizon;
  if (frame_w <= 0 || frame_h <= 0 || roi_w <= 0 || roi_h <= 0) {
    return horizon;
  }
  IsectRect roi{roi_x, roi_y, roi_w, roi_h};
  IsectRect clip{0, 0, frame_w, frame_h};
  const IsectRect valid = intersect_rects(roi, clip);
  if (valid.w <= 0 || valid.h <= 0) {
    return horizon;
  }
  horizon.x = valid.x;
  horizon.y = valid.y;
  horizon.w = valid.w;
  horizon.h = valid.h;
  horizon.valid = true;
  return horizon;
}

bool is_sampleable_canvas_pixel(const ConversionFit fit, const int frame_w, const int frame_h, const int content_w, const int content_h, const int canvas_x, const int canvas_y) {
  if (canvas_x < 0 || canvas_y < 0 || canvas_x >= frame_w || canvas_y >= frame_h) {
    return false;
  }
  if (fit != ConversionFit::Native || content_w <= 0 || content_h <= 0) {
    return true;
  }
  const ContentRect content = content_rect_in_canvas(fit, frame_w, frame_h, content_w, content_h);
  return content.contains(canvas_x, canvas_y);
}

int canvas_x_to_plot_column(const int canvas_x, const WaveformHorizon& horizon, const int plot_w) {
  if (!horizon.valid || horizon.w <= 0 || plot_w <= 0) {
    return 0;
  }
  if (canvas_x < horizon.x) {
    return 0;
  }
  if (canvas_x >= horizon.x + horizon.w) {
    return plot_w - 1;
  }
  const int rel = canvas_x - horizon.x;
  return std::min(plot_w - 1, (rel * plot_w) / horizon.w);
}

int pq_spaced_plot_y(const float nits, const int plot_y, const int plot_h, const int max_nits) {
  return pq_spaced_plot_y_impl(nits, plot_y, plot_h, 1.0F / hdr_color::linear_nits_to_pq_signal(max_nits));
}

int nits_to_pq_spaced_plot_y(const float nits, const PanePlotParams& pane) {
  return pq_spaced_plot_y(nits, pane.plot_y, pane.plot_h);
}

int pq_spaced_plot_row_lookup(const float nits, const int plot_y, const int plot_h, const int max_nits) {
  thread_local PqPlotYLut lut;
  lut.ensure(plot_y, plot_h, max_nits);
  return lut.lookup(nits);
}

int pq_plot_y_lut_max_graticule_error(const int plot_y, const int plot_h) {
  thread_local PqPlotYLut lut;
  lut.ensure(plot_y, plot_h);
  int max_err = 0;
  for (const auto& tick : kAxisTicks) {
    const float nits = tick.nits;
    const int exact = pq_spaced_plot_y_impl(nits, plot_y, plot_h);
    const int approx = lut.lookup(nits);
    max_err = std::max(max_err, std::abs(exact - approx));
  }
  return max_err;
}

void raster_waveform_pane(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, const int pane_width, const int pane_height,
                          const AVColorTransferCharacteristic trc, std::vector<uint8_t>& rgb, PanePlotParams& params_out, PaneStats& stats_out, const float sdr_white_nits, const hdr_scope::WaveformOptions& options) {
  rgb.assign(static_cast<size_t>(pane_width) * static_cast<size_t>(pane_height) * 3, 0);
  params_out = {0, 0, pane_width, pane_height};
  stats_out = {};

  if (frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr || frame.linesize[0] < frame.width * 6 || !horizon.valid) {
    return;
  }
  if (!hdr_metadata::is_native_comparison_transfer(trc)) {
    return;
  }
  thread_local PqPlotYLut plot_y_lut;
  plot_y_lut.ensure(params_out.plot_y, params_out.plot_h, options.max_nits);
  if (options.graticule) {
    draw_graticule(rgb, pane_width, pane_height, plot_y_lut);
  }

  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  if (!bounds.valid) {
    return;
  }

  const uint8_t* base = frame.data[0];
  const int linesize = frame.linesize[0];
  const int plot_w = params_out.plot_w;
  const int sample_h = bounds.y1 - bounds.y0;
  const int dist_stride = std::max(1, (sample_h + kMaxDistributionRows - 1) / kMaxDistributionRows);
  stats_out.distribution_row_stride = dist_stride;

  std::vector<uint16_t> rel_x_to_ox;
  build_rel_x_to_plot_ox(horizon, plot_w, params_out.plot_x, rel_x_to_ox);
  if (rel_x_to_ox.empty()) {
    return;
  }

  PeakScanSlice peaks;
  peaks.column_peak.assign(static_cast<size_t>(plot_w), 0.0F);

  PeakScanContext scan_ctx;
  scan_ctx.base = base;
  scan_ctx.linesize = linesize;
  scan_ctx.bounds_x0 = bounds.x0;
  scan_ctx.bounds_x1 = bounds.x1;
  scan_ctx.horizon_x = horizon.x;
  scan_ctx.rel_x_to_ox = &rel_x_to_ox;
  scan_ctx.plot_x = params_out.plot_x;
  scan_ctx.plot_w = plot_w;
  scan_ctx.trc = trc;
  scan_ctx.rgb_lut = hdr_color::hdr_rgb48_linearization_lut(trc);
  scan_ctx.sdr_white_nits = sdr_white_nits;
  scan_ctx.primaries = frame.color_primaries;

  const int slice_count = effective_waveform_row_slices(sample_h, bounds.x1 - bounds.x0);
  if (slice_count <= 1) {
    peak_scan_row_range(scan_ctx, bounds.y0, bounds.y1, peaks);
  } else {
    RowWorkers& workers = waveform_row_workers(slice_count);
    std::vector<PeakScanSlice> slices(static_cast<size_t>(slice_count));
    for (PeakScanSlice& slice : slices) {
      slice.column_peak.assign(static_cast<size_t>(plot_w), 0.0F);
    }
    workers.run_static_indexed(sample_h, [&](const int start_row, const int end_row, const int worker_idx) {
      if (worker_idx < 0 || worker_idx >= slice_count) {
        return;
      }
      const int sy0 = bounds.y0 + start_row;
      const int sy1 = bounds.y0 + end_row;
      peak_scan_row_range(scan_ctx, sy0, sy1, slices[static_cast<size_t>(worker_idx)]);
    });
    merge_peak_slices(slices, peaks);
  }

  if (options.intensity > 0) {
    draw_distribution_trace_rows(scan_ctx, bounds.y0, bounds.y1, dist_stride, plot_y_lut, pane_width, pane_height, rgb, options.intensity);
  }

  // The HLG brightness curve is monotonic. Applying it only to the overall
  // and column maxima retains single-pixel peaks without a pow() per pixel.
  const bool hlg = trc == AVCOL_TRC_ARIB_STD_B67;
  stats_out.peak_nits = hlg ? hlg_scene_luminance_to_nits(peaks.peak_luminance) : peaks.peak_luminance;
  stats_out.has_samples = true;
  stats_out.peak_rows.assign(plot_w, kNoPeak);
  const auto red = static_cast<uint8_t>(std::lround(255 * options.intensity));
  const auto green = static_cast<uint8_t>(std::lround(220 * options.intensity));
  const auto blue = static_cast<uint8_t>(std::lround(110 * options.intensity));
  for (int bin = 0; bin < plot_w; ++bin) {
    const float luminance = peaks.column_peak[static_cast<size_t>(bin)];
    const float peak = hlg ? hlg_scene_luminance_to_nits(luminance) : luminance;
    if (peak <= 0.0F) {
      continue;
    }
    const int ox = params_out.plot_x + bin;
    if (peak > options.max_nits) {
      // Preserve the horizontal location even if the brightest row wasn't sampled for the trace.
      stats_out.peak_rows[bin] = kPeakAboveRange;
      set_pixel(rgb, pane_width, pane_height, ox, 0, 255, 115, 80);
    } else if (options.intensity > 0) {
      stats_out.peak_rows[bin] = plot_y_lut.lookup(peak);
      set_pixel(rgb, pane_width, pane_height, ox, stats_out.peak_rows[bin], red, green, blue);
    }
  }
}

std::string build_window_title_suffix(const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc, const PaneStats& left_stats, const PaneStats& right_stats, const int max_nits) {
  std::string trc_label = hdr_color::native_hdr_transfer_label(left_trc);
  if (left_trc != right_trc) {
    trc_label = "L " + trc_label + " / R " + hdr_color::native_hdr_transfer_label(right_trc);
  }
  const int dist_stride = std::max(left_stats.distribution_row_stride, right_stats.distribution_row_stride);
  char left_peak[24];
  char right_peak[24];
  auto format_peak = [](const float peak, char* out, const size_t out_size) {
    if (peak < 16.0F) {
      std::snprintf(out, out_size, "%.1f", peak);
    } else {
      std::snprintf(out, out_size, "%.0f", peak);
    }
  };
  format_peak(left_stats.peak_nits, left_peak, sizeof(left_peak));
  format_peak(right_stats.peak_nits, right_peak, sizeof(right_peak));
  char buf[240];
  const std::string interval = dist_stride == 1 ? "row" : std::to_string(dist_stride) + " rows";
  std::snprintf(buf, sizeof(buf), "%s | 0–%d nits | L peak=%s R peak=%s | full column peaks, trace every %s", trc_label.c_str(), max_nits, left_peak, right_peak, interval.c_str());
  return buf;
}

HstackLayout hstack_layout(const int pane_width, const int pane_height) {
  HstackLayout layout;
  layout.pane_width = pane_width;
  layout.pane_height = pane_height;
  layout.out_width = pane_width * 2;
  layout.out_height = pane_height;
  layout.left_pane_x = 0;
  layout.right_pane_x = pane_width;
  return layout;
}

bool build_hstack_waveform_bitmap(const AVFrame& left, const AVFrame& right, const ConversionFit fit, const int left_content_w, const int left_content_h, const int right_content_w,
                                  const int right_content_h, const int roi_x, const int roi_y, const int roi_w, const int roi_h, const int pane_width, const int pane_height,
                                  std::vector<uint8_t>& rgb, HstackLayout& layout_out, std::string& title_suffix_out, const float sdr_white_nits,
                                  const hdr_scope::WaveformOptions& options, std::array<PaneStats, 2>* stats_out) {
  if (left.format != AV_PIX_FMT_RGB48LE || right.format != AV_PIX_FMT_RGB48LE) {
    return false;
  }
  if (pane_width <= 0 || pane_height <= 0 || left.width <= 0 || left.height <= 0 || right.width != left.width || right.height != left.height) {
    return false;
  }
  const AVColorTransferCharacteristic left_trc = hdr_metadata::is_native_comparison_transfer(left.color_trc) ? left.color_trc : AVCOL_TRC_UNSPECIFIED;
  const AVColorTransferCharacteristic right_trc = hdr_metadata::is_native_comparison_transfer(right.color_trc) ? right.color_trc : AVCOL_TRC_UNSPECIFIED;
  if (!hdr_metadata::is_native_comparison_transfer(left_trc) || !hdr_metadata::is_native_comparison_transfer(right_trc)) {
    return false;
  }

  layout_out = hstack_layout(pane_width, pane_height);
  rgb.assign(static_cast<size_t>(layout_out.out_width) * static_cast<size_t>(layout_out.out_height) * 3, 0);

  const WaveformHorizon horizon = shared_waveform_horizon(left.width, left.height, roi_x, roi_y, roi_w, roi_h);
  if (!horizon.valid) {
    return false;
  }

  std::vector<uint8_t> left_pane;
  std::vector<uint8_t> right_pane;
  PanePlotParams left_params;
  PanePlotParams right_params;
  PaneStats left_stats;
  PaneStats right_stats;

  raster_waveform_pane(left, horizon, fit, left_content_w, left_content_h, pane_width, pane_height, left_trc, left_pane, left_params, left_stats, sdr_white_nits, options);
  raster_waveform_pane(right, horizon, fit, right_content_w, right_content_h, pane_width, pane_height, right_trc, right_pane, right_params, right_stats, sdr_white_nits, options);

  if (left_params.plot_w != right_params.plot_w || left_params.plot_h != right_params.plot_h) {
    return false;
  }

  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(layout_out.out_width)) * 3, left_pane.data() + static_cast<size_t>(y) * static_cast<size_t>(pane_width) * 3,
                static_cast<size_t>(pane_width) * 3);
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(layout_out.out_width) + static_cast<size_t>(pane_width)) * 3,
                right_pane.data() + static_cast<size_t>(y) * static_cast<size_t>(pane_width) * 3, static_cast<size_t>(pane_width) * 3);
  }

  title_suffix_out = build_window_title_suffix(left_trc, right_trc, left_stats, right_stats, options.max_nits);
  if (stats_out) {
    *stats_out = {{std::move(left_stats), std::move(right_stats)}};
  }
  return true;
}

}  // namespace hdr_luminance_waveform