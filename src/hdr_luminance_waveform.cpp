#include "hdr_luminance_waveform.h"
#include "hdr_luminance_waveform_slice.h"
#include "hdr_color.h"
#include "hdr_metadata.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace hdr_luminance_waveform {

int pq_spaced_plot_y_impl(const float nits, const int plot_y, const int plot_h);

namespace {

constexpr float kGraticuleNits[] = {0.0F, 100.0F, 203.0F, 400.0F, 1000.0F, 4000.0F, 10000.0F};
constexpr int kNitsLutBins = 10001;
constexpr int kNitsLutRoundMin = 16;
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

struct SampleBounds {
  int x0{0};
  int y0{0};
  int x1{0};
  int y1{0};
  bool valid{false};
};

SampleBounds sample_bounds_for_horizon(const WaveformHorizon& horizon, const ConversionFit fit, const int frame_w, const int frame_h, const int content_w, const int content_h) {
  SampleBounds b;
  if (!horizon.valid) {
    return b;
  }
  b.x0 = horizon.x;
  b.y0 = horizon.y;
  b.x1 = horizon.x + horizon.w;
  b.y1 = horizon.y + horizon.h;
  if (fit == ConversionFit::Native && content_w > 0 && content_h > 0) {
    const ContentRect content = content_rect_in_canvas(fit, frame_w, frame_h, content_w, content_h);
    b.x0 = std::max(b.x0, content.x);
    b.y0 = std::max(b.y0, content.y);
    b.x1 = std::min(b.x1, content.x + content.width);
    b.y1 = std::min(b.y1, content.y + content.height);
  }
  b.valid = b.x1 > b.x0 && b.y1 > b.y0;
  return b;
}

struct PqPlotYLut {
  int plot_y{0};
  int plot_h{0};
  std::array<uint16_t, kNitsLutBins> plot_row{};

  void ensure(const int py, const int ph) {
    if (py == plot_y && ph == plot_h && plot_h > 0) {
      return;
    }
    plot_y = py;
    plot_h = ph;
    for (int n = 0; n < kNitsLutRoundMin; ++n) {
      plot_row[static_cast<size_t>(n)] = static_cast<uint16_t>(pq_spaced_plot_y_impl(static_cast<float>(n), py, ph));
    }
    for (int n = kNitsLutRoundMin; n < kNitsLutBins; ++n) {
      plot_row[static_cast<size_t>(n)] = static_cast<uint16_t>(pq_spaced_plot_y_impl(static_cast<float>(n), py, ph));
    }
  }

  int lookup(const float nits) const {
    if (plot_h <= 0) {
      return plot_y;
    }
    if (nits < static_cast<float>(kNitsLutRoundMin)) {
      return pq_spaced_plot_y_impl(nits, plot_y, plot_h);
    }
    int idx = static_cast<int>(std::lround(nits));
    if (idx < kNitsLutRoundMin) {
      idx = kNitsLutRoundMin;
    } else if (idx >= kNitsLutBins) {
      idx = kNitsLutBins - 1;
    }
    return static_cast<int>(plot_row[static_cast<size_t>(idx)]);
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

void draw_vline(std::vector<uint8_t>& rgb, const int width, const int height, const int x, const int y0, const int y1, const uint8_t r, const uint8_t g, const uint8_t b) {
  const int ya = std::max(0, y0);
  const int yb = std::min(height - 1, y1);
  for (int y = ya; y <= yb; ++y) {
    set_pixel(rgb, width, height, x, y, r, g, b);
  }
}

void draw_side_mark(std::vector<uint8_t>& rgb, const int width, const int height, const int x, const int y, const char side, const uint8_t r, const uint8_t g, const uint8_t b) {
  if (side == 'L' || side == 'l') {
    draw_vline(rgb, width, height, x, y, y + 4, r, g, b);
    draw_hline(rgb, width, height, x, x + 2, y + 4, r, g, b);
  } else if (side == 'R' || side == 'r') {
    draw_vline(rgb, width, height, x + 2, y, y + 4, r, g, b);
    draw_hline(rgb, width, height, x, x + 2, y, r, g, b);
    draw_hline(rgb, width, height, x, x + 2, y + 4, r, g, b);
  }
}

constexpr uint8_t kGlyph3x5[13][5] = {
    {0x7, 0x5, 0x5, 0x5, 0x7},
    {0x2, 0x6, 0x2, 0x2, 0x7},
    {0x7, 0x1, 0x7, 0x4, 0x7},
    {0x7, 0x1, 0x7, 0x1, 0x7},
    {0x5, 0x5, 0x7, 0x1, 0x1},
    {0x7, 0x4, 0x7, 0x1, 0x7},
    {0x7, 0x4, 0x7, 0x5, 0x7},
    {0x7, 0x1, 0x2, 0x2, 0x2},
    {0x7, 0x5, 0x7, 0x5, 0x7},
    {0x7, 0x5, 0x7, 0x1, 0x7},
    {0x0, 0x0, 0x0, 0x0, 0x0},
    {0x4, 0x4, 0x4, 0x4, 0x4},
    {0x0, 0x0, 0x7, 0x0, 0x0},
};

int glyph_index_for_char(const char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c == '-') {
    return 11;
  }
  return -1;
}

void draw_glyph_3x5(std::vector<uint8_t>& rgb, const int width, const int height, const int x0, const int y0, const int glyph_index, const uint8_t r, const uint8_t g, const uint8_t b) {
  if (glyph_index < 0 || glyph_index > 11) {
    return;
  }
  for (int row = 0; row < 5; ++row) {
    const uint8_t bits = kGlyph3x5[glyph_index][row];
    for (int col = 0; col < 3; ++col) {
      if ((bits >> (2 - col)) & 1) {
        set_pixel(rgb, width, height, x0 + col, y0 + row, r, g, b);
      }
    }
  }
}

void draw_k_glyph(std::vector<uint8_t>& rgb, const int width, const int height, const int x0, const int y0, const uint8_t r, const uint8_t g, const uint8_t b) {
  draw_glyph_3x5(rgb, width, height, x0, y0, 4, r, g, b);
  set_pixel(rgb, width, height, x0 + 2, y0 + 2, r, g, b);
  set_pixel(rgb, width, height, x0 + 1, y0 + 3, r, g, b);
  set_pixel(rgb, width, height, x0 + 2, y0 + 4, r, g, b);
}

void draw_text_3x5(std::vector<uint8_t>& rgb, const int width, const int height, int x, int y, const char* text, const uint8_t r, const uint8_t g, const uint8_t b) {
  if (text == nullptr) {
    return;
  }
  for (const char* p = text; *p != '\0'; ++p) {
    if (*p == 'k' || *p == 'K') {
      draw_k_glyph(rgb, width, height, x, y, r, g, b);
      x += 4;
      continue;
    }
    const int gi = glyph_index_for_char(*p);
    if (gi >= 0) {
      draw_glyph_3x5(rgb, width, height, x, y, gi, r, g, b);
      x += 4;
    }
  }
}

void format_graticule_nits_label(const float nits, char* out, const size_t out_size) {
  if (nits >= 9999.5F) {
    std::snprintf(out, out_size, "10k");
  } else if (nits >= 999.5F) {
    std::snprintf(out, out_size, "%dk", static_cast<int>(std::lround(nits / 1000.0F)));
  } else {
    std::snprintf(out, out_size, "%d", static_cast<int>(std::lround(nits)));
  }
}

void draw_graticule_and_labels(std::vector<uint8_t>& rgb, const int pane_width, const int pane_height, const PanePlotParams& pane, const PqPlotYLut& lut) {
  for (const float nits : kGraticuleNits) {
    const int y = lut.lookup(nits);
    draw_hline(rgb, pane_width, pane_height, pane.plot_x, pane.plot_x + pane.plot_w - 1, y, 40, 40, 40);
    draw_hline(rgb, pane_width, pane_height, pane.plot_x - 8, pane.plot_x - 1, y, 120, 120, 120);
    char label[16];
    format_graticule_nits_label(nits, label, sizeof(label));
    const int label_y = std::max(0, std::min(pane_height - 6, y - 2));
    draw_text_3x5(rgb, pane_width, pane_height, 2, label_y, label, 200, 200, 200);
  }
}

void init_pane_layout(const int pane_width, const int pane_height, PanePlotParams& params_out) {
  params_out.plot_x = kDefaultAxisLabelMargin;
  params_out.plot_y = 4;
  params_out.plot_w = std::max(1, pane_width - kDefaultAxisLabelMargin - 4);
  params_out.plot_h = std::max(1, pane_height - kPlotBottomLegend - params_out.plot_y);
}

float y_bt2020_nits_from_rgb48(const uint16_t r, const uint16_t g, const uint16_t b, const AVColorTransferCharacteristic trc) {
  if (trc == AVCOL_TRC_SMPTE2084) {
    hdr_color::ensure_pq_rgb48_lut_initialized();
    const float rn = hdr_color::pq_rgb48_full_range_sample_to_nits(r);
    const float gn = hdr_color::pq_rgb48_full_range_sample_to_nits(g);
    const float bn = hdr_color::pq_rgb48_full_range_sample_to_nits(b);
    return hdr_color::bt2020_photometric_luminance_nits(rn, gn, bn);
  }
  if (trc == AVCOL_TRC_ARIB_STD_B67) {
    hdr_color::ensure_hlg_rgb48_lut_initialized();
    const float rs = hdr_color::hlg_rgb48_full_range_sample_to_relative_linear(r);
    const float gs = hdr_color::hlg_rgb48_full_range_sample_to_relative_linear(g);
    const float bs = hdr_color::hlg_rgb48_full_range_sample_to_relative_linear(b);
    const float y_scene = hdr_color::kBt2020LumaCoeffR * rs + hdr_color::kBt2020LumaCoeffG * gs + hdr_color::kBt2020LumaCoeffB * bs;
    const float y_pos = std::max(y_scene, 0.0F);
    const float gain = hdr_color::kHlgReferencePeakNits * std::pow(y_pos, hdr_color::kHlgSystemGamma - 1.0F);
    return gain * y_scene;
  }
  const std::array<float, 3> nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(r, g, b, trc);
  return hdr_color::bt2020_photometric_luminance_nits(nits[0], nits[1], nits[2]);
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
  float peak_nits{0.0F};
  bool any_above_10k{false};
};

struct PeakScanContext {
  const uint8_t* base{nullptr};
  int linesize{0};
  int bounds_x0{0};
  int bounds_x1{0};
  int bounds_y0{0};
  int horizon_x{0};
  int horizon_w{0};
  const std::vector<uint16_t>* rel_x_to_ox{nullptr};
  int plot_x{0};
  int plot_w{0};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
};

void peak_scan_row_range(const PeakScanContext& ctx, const int sy0, const int sy1, PeakScanSlice& slice_out) {
  for (int sy = sy0; sy < sy1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(sy) * ctx.linesize);
    for (int sx = ctx.bounds_x0; sx < ctx.bounds_x1; ++sx) {
      const int rel = sx - ctx.horizon_x;
      if (rel < 0 || rel >= ctx.horizon_w) {
        continue;
      }
      const uint16_t* px = row + sx * 3;
      const float y_nits = y_bt2020_nits_from_rgb48(px[0], px[1], px[2], ctx.trc);
      if (y_nits > kFixedAxisMaxNits + 0.5F) {
        slice_out.any_above_10k = true;
      }
      slice_out.peak_nits = std::max(slice_out.peak_nits, y_nits);
      const int ox = static_cast<int>((*ctx.rel_x_to_ox)[static_cast<size_t>(rel)]);
      const int bin = ox - ctx.plot_x;
      if (bin >= 0 && bin < ctx.plot_w) {
        slice_out.column_peak[static_cast<size_t>(bin)] = std::max(slice_out.column_peak[static_cast<size_t>(bin)], y_nits);
      }
    }
  }
}

RowWorkers& waveform_row_workers(const int slice_count) {
  thread_local std::unique_ptr<RowWorkers> pool;
  thread_local int pool_size = 0;
  if (!pool || pool_size != slice_count) {
    pool = std::make_unique<RowWorkers>(slice_count);
    pool_size = slice_count;
  }
  return *pool;
}

void merge_peak_slices(const std::vector<PeakScanSlice>& slices, std::vector<float>& column_peak, PaneStats& stats_out) {
  for (const PeakScanSlice& slice : slices) {
    if (slice.any_above_10k) {
      stats_out.any_above_10k = true;
    }
    stats_out.peak_nits = std::max(stats_out.peak_nits, slice.peak_nits);
    for (int bin = 0; bin < static_cast<int>(column_peak.size()); ++bin) {
      column_peak[static_cast<size_t>(bin)] = std::max(column_peak[static_cast<size_t>(bin)], slice.column_peak[static_cast<size_t>(bin)]);
    }
  }
}

void draw_distribution_trace_rows(const PeakScanContext& ctx, const int bounds_y0, const int bounds_y1, const int dist_stride, const PqPlotYLut& plot_y_lut, const int pane_width, const int pane_height,
                                  std::vector<uint8_t>& rgb) {
  for (int sy = bounds_y0; sy < bounds_y1; ++sy) {
    if ((sy - bounds_y0) % dist_stride != 0) {
      continue;
    }
    const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(sy) * ctx.linesize);
    for (int sx = ctx.bounds_x0; sx < ctx.bounds_x1; ++sx) {
      const int rel = sx - ctx.horizon_x;
      if (rel < 0 || rel >= ctx.horizon_w) {
        continue;
      }
      const uint16_t* px = row + sx * 3;
      const float y_nits = y_bt2020_nits_from_rgb48(px[0], px[1], px[2], ctx.trc);
      const int ox = static_cast<int>((*ctx.rel_x_to_ox)[static_cast<size_t>(rel)]);
      const int py = plot_y_lut.lookup(std::min(y_nits, kFixedAxisMaxNits));
      set_pixel(rgb, pane_width, pane_height, ox, py, 170, 170, 170);
    }
  }
}

}  // namespace

int pq_spaced_plot_y_impl(const float nits, const int plot_y, const int plot_h) {
  if (plot_h <= 0) {
    return plot_y;
  }
  const float clamped = std::max(0.0F, std::min(nits, kFixedAxisMaxNits));
  const float pq = hdr_color::linear_nits_to_pq_signal(clamped);
  return plot_y + static_cast<int>(std::lround((1.0F - pq) * static_cast<float>(plot_h - 1)));
}

float absolute_y_nits_from_rgb48(const uint16_t r, const uint16_t g, const uint16_t b, const AVColorTransferCharacteristic trc) {
  return y_bt2020_nits_from_rgb48(r, g, b, trc);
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

int pq_spaced_plot_y(const float nits, const int plot_y, const int plot_h) {
  return pq_spaced_plot_y_impl(nits, plot_y, plot_h);
}

int nits_to_pq_spaced_plot_y(const float nits, const PanePlotParams& pane) {
  return pq_spaced_plot_y(nits, pane.plot_y, pane.plot_h);
}

int pq_spaced_plot_row_lookup(const float nits, const int plot_y, const int plot_h) {
  thread_local PqPlotYLut lut;
  lut.ensure(plot_y, plot_h);
  return lut.lookup(nits);
}

int pq_plot_y_lut_max_graticule_error(const int plot_y, const int plot_h) {
  thread_local PqPlotYLut lut;
  lut.ensure(plot_y, plot_h);
  int max_err = 0;
  for (const float nits : kGraticuleNits) {
    if (nits < static_cast<float>(kNitsLutRoundMin)) {
      continue;
    }
    const int exact = pq_spaced_plot_y_impl(nits, plot_y, plot_h);
    const int approx = lut.lookup(nits);
    max_err = std::max(max_err, std::abs(exact - approx));
  }
  return max_err;
}

void raster_waveform_pane(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, const int pane_width, const int pane_height,
                          const AVColorTransferCharacteristic trc, std::vector<uint8_t>& rgb, PanePlotParams& params_out, PaneStats& stats_out) {
  rgb.assign(static_cast<size_t>(pane_width) * static_cast<size_t>(pane_height) * 3, 0);
  init_pane_layout(pane_width, pane_height, params_out);
  stats_out = {};

  if (frame.format != AV_PIX_FMT_RGB48LE || frame.data[0] == nullptr || frame.linesize[0] < frame.width * 6 || !horizon.valid) {
    return;
  }
  if (!hdr_metadata::is_native_hdr_transfer(trc)) {
    return;
  }
  if (trc == AVCOL_TRC_SMPTE2084) {
    hdr_color::ensure_pq_rgb48_lut_initialized();
  } else if (trc == AVCOL_TRC_ARIB_STD_B67) {
    hdr_color::ensure_hlg_rgb48_lut_initialized();
  }

  thread_local PqPlotYLut plot_y_lut;
  plot_y_lut.ensure(params_out.plot_y, params_out.plot_h);
  draw_graticule_and_labels(rgb, pane_width, pane_height, params_out, plot_y_lut);

  const SampleBounds bounds = sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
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

  std::vector<float> column_peak(static_cast<size_t>(plot_w), 0.0F);

  PeakScanContext scan_ctx;
  scan_ctx.base = base;
  scan_ctx.linesize = linesize;
  scan_ctx.bounds_x0 = bounds.x0;
  scan_ctx.bounds_x1 = bounds.x1;
  scan_ctx.bounds_y0 = bounds.y0;
  scan_ctx.horizon_x = horizon.x;
  scan_ctx.horizon_w = horizon.w;
  scan_ctx.rel_x_to_ox = &rel_x_to_ox;
  scan_ctx.plot_x = params_out.plot_x;
  scan_ctx.plot_w = plot_w;
  scan_ctx.trc = trc;

  const int slice_count = effective_waveform_row_slices(sample_h, bounds.x1 - bounds.x0);
  if (slice_count <= 1) {
    PeakScanSlice single;
    single.column_peak = column_peak;
    peak_scan_row_range(scan_ctx, bounds.y0, bounds.y1, single);
    column_peak = std::move(single.column_peak);
    stats_out.peak_nits = single.peak_nits;
    stats_out.any_above_10k = single.any_above_10k;
    draw_distribution_trace_rows(scan_ctx, bounds.y0, bounds.y1, dist_stride, plot_y_lut, pane_width, pane_height, rgb);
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
    merge_peak_slices(slices, column_peak, stats_out);
    draw_distribution_trace_rows(scan_ctx, bounds.y0, bounds.y1, dist_stride, plot_y_lut, pane_width, pane_height, rgb);
  }

  for (int bin = 0; bin < plot_w; ++bin) {
    const float peak = column_peak[static_cast<size_t>(bin)];
    if (peak <= 0.0F) {
      continue;
    }
    const int ox = params_out.plot_x + bin;
    const int py = plot_y_lut.lookup(std::min(peak, kFixedAxisMaxNits));
    set_pixel(rgb, pane_width, pane_height, ox, py, 255, 220, 110);
    if (peak > kFixedAxisMaxNits + 0.5F) {
      set_pixel(rgb, pane_width, pane_height, ox, params_out.plot_y, 255, 80, 80);
    }
  }

  const int legend_y = pane_height - kPlotBottomLegend + 4;
  draw_hline(rgb, pane_width, pane_height, params_out.plot_x, pane_width - 2, legend_y, 60, 60, 60);
}

std::string build_window_title_suffix(const AVColorTransferCharacteristic trc, const PaneStats& left_stats, const PaneStats& right_stats) {
  const char* trc_label = hdr_color::native_hdr_transfer_label(trc);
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
  char buf[480];
  std::snprintf(buf, sizeof(buf),
                "Yvideo nits pre-display (%s) | fixed 0-10k PQ-Y | L peak=%s R peak=%s | peaks=full scan; trace~1/%d rows; gold=column peak | WIP live",
                trc_label, left_peak, right_peak, dist_stride);
  std::string s(buf);
  if (left_stats.any_above_10k || right_stats.any_above_10k) {
    s += " [>10k]";
  }
  return s;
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
                                  std::vector<uint8_t>& rgb, HstackLayout& layout_out, std::string& title_suffix_out) {
  if (left.format != AV_PIX_FMT_RGB48LE || right.format != AV_PIX_FMT_RGB48LE) {
    return false;
  }
  if (left.width <= 0 || left.height <= 0 || right.width != left.width || right.height != left.height) {
    return false;
  }
  const AVColorTransferCharacteristic left_trc = hdr_metadata::is_native_hdr_transfer(left.color_trc) ? left.color_trc : AVCOL_TRC_UNSPECIFIED;
  const AVColorTransferCharacteristic right_trc = hdr_metadata::is_native_hdr_transfer(right.color_trc) ? right.color_trc : AVCOL_TRC_UNSPECIFIED;
  if (!hdr_metadata::is_native_hdr_transfer(left_trc) || left_trc != right_trc) {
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

  raster_waveform_pane(left, horizon, fit, left_content_w, left_content_h, pane_width, pane_height, left_trc, left_pane, left_params, left_stats);
  raster_waveform_pane(right, horizon, fit, right_content_w, right_content_h, pane_width, pane_height, right_trc, right_pane, right_params, right_stats);

  if (left_params.plot_w != right_params.plot_w || left_params.plot_h != right_params.plot_h) {
    return false;
  }

  draw_side_mark(left_pane, pane_width, pane_height, pane_width - 12, 2, 'L', 255, 128, 128);
  draw_side_mark(right_pane, pane_width, pane_height, pane_width - 12, 2, 'R', 128, 128, 255);

  for (int y = 0; y < pane_height; ++y) {
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(layout_out.out_width)) * 3, left_pane.data() + static_cast<size_t>(y) * static_cast<size_t>(pane_width) * 3,
                static_cast<size_t>(pane_width) * 3);
    std::memcpy(rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(layout_out.out_width) + static_cast<size_t>(pane_width)) * 3,
                right_pane.data() + static_cast<size_t>(y) * static_cast<size_t>(pane_width) * 3, static_cast<size_t>(pane_width) * 3);
  }

  title_suffix_out = build_window_title_suffix(left_trc, left_stats, right_stats);
  return true;
}

}  // namespace hdr_luminance_waveform