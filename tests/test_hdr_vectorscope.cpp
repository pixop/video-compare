#include "format_converter.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "hdr_luminance_waveform.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_color.h"
#include "hdr_native_fp16_upload.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <atomic>
#include <thread>
#include <vector>
extern "C" {
#include <libswscale/swscale.h>
}
extern "C" {
#include <libavutil/imgutils.h>
}

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

struct GridCoord {
  int cb{0};
  int cr{0};
};

int round_half_away_from_zero_i128(const __int128 num, const __int128 den) {
  if (den == 0) {
    return 0;
  }
  if (num >= 0) {
    return static_cast<int>((num + den / 2) / den);
  }
  return static_cast<int>((num - den / 2) / den);
}

int clamp_grid_oracle(int v) {
  if (v < 0) {
    return 0;
  }
  if (v > 256) {
    return 256;
  }
  return v;
}

GridCoord oracle_project_rational(const uint16_t r, const uint16_t g, const uint16_t b) {
  const int64_t R = r;
  const int64_t G = g;
  const int64_t B = b;
  const int64_t Ym = 2627 * R + 6780 * G + 593 * B;
  const __int128 cb_num = (__int128)128 * 18814LL * 65535LL + (__int128)256 * (B * 10000LL - Ym);
  const __int128 cb_den = (__int128)18814LL * 65535LL;
  const __int128 cr_num = (__int128)128 * 14746LL * 65535LL - (__int128)256 * (R * 10000LL - Ym);
  const __int128 cr_den = (__int128)14746LL * 65535LL;
  GridCoord out;
  out.cb = clamp_grid_oracle(round_half_away_from_zero_i128(cb_num, cb_den));
  out.cr = clamp_grid_oracle(round_half_away_from_zero_i128(cr_num, cr_den));
  return out;
}

GridCoord oracle_project(const uint16_t r, const uint16_t g, const uint16_t b) { return oracle_project_rational(r, g, b); }

uint16_t narrow10_to_rgb48(const int v10) {
  const float nr = (static_cast<float>(v10) - 64.0F) / 876.0F;
  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, nr)) * 65535.0F));
}

uint16_t full10_to_rgb48(const int v10) {
  const float nr = static_cast<float>(v10) / 1023.0F;
  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, nr)) * 65535.0F));
}

struct FrameHolder {
  AVFrame* frame{nullptr};
  explicit FrameHolder(int w, int h, AVColorTransferCharacteristic trc, AVColorPrimaries primaries = AVCOL_PRI_BT2020) {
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

  void fill_rgb(uint16_t r, uint16_t g, uint16_t b) {
    for (int y = 0; y < frame->height; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);
      for (int x = 0; x < frame->width; ++x) {
        row[x * 3 + 0] = r;
        row[x * 3 + 1] = g;
        row[x * 3 + 2] = b;
      }
    }
  }
};

bool dispatch_slots_are(const std::array<uint8_t, 4>& expect) {
  const auto& got = hdr_vectorscope::last_vectorscope_dispatch_slots();
  return got == expect;
}

bool panes_equal(const hdr_vectorscope::PaneVectorscope& a, const hdr_vectorscope::PaneVectorscope& b) {
  return a.valid_total == b.valid_total && a.bins == b.bins && a.availability == b.availability;
}

bool bins_sum_to_valid(const hdr_vectorscope::PaneVectorscope& pane) {
  uint64_t sum = 0;
  for (uint64_t c : pane.bins) {
    sum += c;
  }
  return sum == pane.valid_total;
}

int test_table6_boundary_rounding() {
  const uint16_t r = 33260;
  const uint16_t g = 45964;
  const uint16_t b = 60592;
  const GridCoord rational = oracle_project_rational(r, g, b);
  const auto prod = hdr_vectorscope::project_rgb48_table6(r, g, b);
  if (rational.cb != 163 || rational.cr != 155) {
    return fail("rational oracle boundary case");
  }
  if (prod.cb != rational.cb || prod.cr != rational.cr) {
    return fail("production Table 6 must match rational oracle at boundaries");
  }
  for (const uint16_t rp : {static_cast<uint16_t>(r - 1), r, static_cast<uint16_t>(r + 1)}) {
    const GridCoord o = oracle_project_rational(rp, g, b);
    const auto p = hdr_vectorscope::project_rgb48_table6(rp, g, b);
    if (p.cb != o.cb || p.cr != o.cr) {
      return fail("boundary neighbor must match rational oracle");
    }
  }
  return EXIT_SUCCESS;
}

int test_reference_coordinates() {
  const struct Case {
    const char* name;
    uint16_t r, g, b;
    int expect_cb;
    int expect_cr;
  } neutrals[] = {
      {"black", 0, 0, 0, 128, 128},
      {"gray", 32768, 32768, 32768, 128, 128},
      {"white", 65535, 65535, 65535, 128, 128},
  };
  for (const auto& c : neutrals) {
    const GridCoord oracle = oracle_project(c.r, c.g, c.b);
    const auto prod = hdr_vectorscope::project_rgb48_table6(c.r, c.g, c.b);
    if (oracle.cb != c.expect_cb || oracle.cr != c.expect_cr) {
      return fail(std::string("oracle ") + c.name);
    }
    if (prod.cb != c.expect_cb || prod.cr != c.expect_cr) {
      return fail(std::string("production ") + c.name);
    }
  }
  const uint16_t hlg_red_r = narrow10_to_rgb48(721);
  const uint16_t hlg_red_g = narrow10_to_rgb48(64);
  const uint16_t hlg_red_b = narrow10_to_rgb48(64);
  const auto hlg_oracle = oracle_project(hlg_red_r, hlg_red_g, hlg_red_b);
  const auto hlg_prod = hdr_vectorscope::project_rgb48_table6(hlg_red_r, hlg_red_g, hlg_red_b);
  if (hlg_oracle.cb != 101 || hlg_oracle.cr != 32 || hlg_prod.cb != 101 || hlg_prod.cr != 32) {
    return fail("HLG 75% narrow red reference");
  }
  const uint16_t pq_red_r = narrow10_to_rgb48(573);
  const auto pq_oracle = oracle_project(pq_red_r, narrow10_to_rgb48(64), narrow10_to_rgb48(64));
  const auto pq_prod = hdr_vectorscope::project_rgb48_table6(pq_red_r, narrow10_to_rgb48(64), narrow10_to_rgb48(64));
  if (pq_oracle.cb != 107 || pq_oracle.cr != 54 || pq_prod.cb != 107 || pq_prod.cr != 54) {
    return fail("PQ 58% narrow red reference");
  }
  const struct Bar {
    int r10, g10, b10;
    int cb, cr;
  } hlg_bars[] = {{721, 64, 64, 101, 32}, {64, 721, 64, 59, 216}, {64, 64, 721, 224, 136}, {64, 721, 721, 155, 224}, {721, 64, 721, 197, 40}, {721, 721, 64, 32, 120}};
  for (const auto& bar : hlg_bars) {
    const auto o = oracle_project(narrow10_to_rgb48(bar.r10), narrow10_to_rgb48(bar.g10), narrow10_to_rgb48(bar.b10));
    if (o.cb != bar.cb || o.cr != bar.cr) {
      return fail("HLG bar oracle");
    }
  }
  const Bar pq_bars[] = {{573, 64, 64, 107, 54}, {64, 573, 64, 74, 196}, {64, 64, 573, 202, 134}, {64, 573, 573, 149, 202}, {573, 64, 573, 182, 60}, {573, 573, 64, 54, 122}};
  for (const auto& bar : pq_bars) {
    const auto o = oracle_project(narrow10_to_rgb48(bar.r10), narrow10_to_rgb48(bar.g10), narrow10_to_rgb48(bar.b10));
    if (o.cb != bar.cb || o.cr != bar.cr) {
      return fail("PQ bar oracle");
    }
  }
  const auto pq_full_red = oracle_project(full10_to_rgb48(594), full10_to_rgb48(0), full10_to_rgb48(0));
  if (pq_full_red.cb != 107 || pq_full_red.cr != 54) {
    return fail("PQ full-range red reference");
  }
  const auto hlg_markers = hdr_vectorscope::reference_markers_for_transfer(AVCOL_TRC_ARIB_STD_B67);
  const auto pq_markers = hdr_vectorscope::reference_markers_for_transfer(AVCOL_TRC_SMPTE2084);
  for (size_t i = 0; i < hlg_markers.size(); ++i) {
    const auto o = oracle_project(narrow10_to_rgb48(hlg_bars[i].r10), narrow10_to_rgb48(hlg_bars[i].g10), narrow10_to_rgb48(hlg_bars[i].b10));
    if (hlg_markers[i].cb != o.cb || hlg_markers[i].cr != o.cr) {
      return fail("HLG marker must match oracle");
    }
  }
  for (size_t i = 0; i < pq_markers.size(); ++i) {
    const auto o = oracle_project(narrow10_to_rgb48(pq_bars[i].r10), narrow10_to_rgb48(pq_bars[i].g10), narrow10_to_rgb48(pq_bars[i].b10));
    if (pq_markers[i].cb != o.cb || pq_markers[i].cr != o.cr) {
      return fail("PQ marker must match oracle");
    }
  }
  return EXIT_SUCCESS;
}

int test_bin_boundaries_and_extrema() {
  const uint16_t ramp[] = {0, 1, 127, 128, 255, 256, 32767, 32768, 65534, 65535};
  for (const uint16_t v : ramp) {
    for (const uint16_t u : ramp) {
      const auto oracle = oracle_project(v, u, 0);
      const auto prod = hdr_vectorscope::project_rgb48_table6(v, u, 0);
      if (prod.cb != oracle.cb || prod.cr != oracle.cr) {
        return fail("ramp projection mismatch");
      }
    }
  }
  const uint16_t r = narrow10_to_rgb48(721);
  const auto prod = hdr_vectorscope::project_rgb48_table6(r, narrow10_to_rgb48(64), narrow10_to_rgb48(64));
  const int idx = hdr_vectorscope::bin_index_from_grid(prod.cb, prod.cr);
  uint32_t batch[2];
  uint16_t row[6] = {r, narrow10_to_rgb48(64), narrow10_to_rgb48(64), r, narrow10_to_rgb48(64), narrow10_to_rgb48(64)};
  hdr_vectorscope::project_rgb48_span_to_bin_indices(row, 0, 2, batch);
  if (batch[0] != static_cast<uint32_t>(idx) || batch[1] != static_cast<uint32_t>(idx)) {
    return fail("span projection must match scalar");
  }
  return EXIT_SUCCESS;
}

int test_fit_parity_stretch_native() {
  FrameHolder stretch(17, 13, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < stretch.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(stretch.frame->data[0] + y * stretch.frame->linesize[0]);
    for (int x = 0; x < stretch.frame->width; ++x) {
      row[x * 3 + 0] = narrow10_to_rgb48(64 + (x * 41 + y * 13) % 800);
      row[x * 3 + 1] = narrow10_to_rgb48(64 + (x * 23 + y * 17) % 800);
      row[x * 3 + 2] = narrow10_to_rgb48(64 + (x * 31 + y * 7) % 800);
    }
  }
  const int cw = 17;
  const int ch = 13;
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(cw, ch, 0, 0, cw, ch);
  hdr_vectorscope::PaneVectorscope stretch_pane;
  hdr_vectorscope::PaneVectorscope native_pane;
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*stretch.frame, horizon, ConversionFit::Stretch, cw, ch, stretch_pane, 4);
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*stretch.frame, horizon, ConversionFit::Native, cw, ch, native_pane, 4);
  if (!panes_equal(stretch_pane, native_pane)) {
    return fail("Stretch and Native must use the same Table 6 bins for identical RGB48");
  }
  return EXIT_SUCCESS;
}

void oracle_accumulate_pane(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int cw, const int ch, hdr_vectorscope::PaneVectorscope& out) {
  out.valid_total = 0;
  out.unavailable_reason.clear();
  if (out.bins_allocated()) {
    out.clear_bins();
  }
  if (!hdr_vectorscope::pane_vectorscope_eligible(frame)) {
    out.availability = hdr_vectorscope::PaneAvailability::Unsupported;
    return;
  }
  out.availability = hdr_vectorscope::PaneAvailability::Supported;
  const hdr_luminance_scope_row::SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, cw, ch);
  if (!bounds.valid) {
    out.availability = hdr_vectorscope::PaneAvailability::EmptyIntersection;
    return;
  }
  out.ensure_bins();
  for (int sy = bounds.y0; sy < bounds.y1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(sy) * frame.linesize[0]);
    for (int x = bounds.x0; x < bounds.x1; ++x) {
      if (!hdr_luminance_waveform::is_sampleable_canvas_pixel(fit, frame.width, frame.height, cw, ch, x, sy)) {
        continue;
      }
      const uint16_t* px = row + x * 3;
      const GridCoord grid = oracle_project(px[0], px[1], px[2]);
      ++out.bins[static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(grid.cb, grid.cr))];
      ++out.valid_total;
    }
  }
}

bool accumulate_matches_oracle_reference(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, const ConversionFit fit, const int cw, const int ch, const int workers) {
  hdr_vectorscope::PaneVectorscope reference;
  hdr_vectorscope::PaneVectorscope candidate;
  oracle_accumulate_pane(frame, horizon, fit, cw, ch, reference);
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(frame, horizon, fit, cw, ch, candidate, workers);
  return panes_equal(reference, candidate) && bins_sum_to_valid(candidate);
}

constexpr int kProjectionChunk = 64;

void append_table6_boundary_samples(std::vector<uint16_t>& rs, std::vector<uint16_t>& gs, std::vector<uint16_t>& bs) {
  const uint16_t cb_boundary_g = 45964;
  const uint16_t cb_boundary_b = 60592;
  const uint16_t cr_boundary_r = 33260;
  for (const uint16_t rp : {static_cast<uint16_t>(cr_boundary_r - 1), cr_boundary_r, static_cast<uint16_t>(cr_boundary_r + 1)}) {
    rs.push_back(rp);
    gs.push_back(cb_boundary_g);
    bs.push_back(cb_boundary_b);
  }
  const uint16_t cr_flip_r = 45000;
  const uint16_t cr_flip_g = 39273;
  const uint16_t cr_flip_b = 50000;
  for (const uint16_t gp : {static_cast<uint16_t>(cr_flip_g - 1), cr_flip_g, static_cast<uint16_t>(cr_flip_g + 1)}) {
    rs.push_back(cr_flip_r);
    gs.push_back(gp);
    bs.push_back(cr_flip_b);
  }
}

bool rgb_at_grid_bin(const std::vector<uint8_t>& rgb, const int stride_width, const int pane_height, const int pane_x0, const int pane_width, const int cb, const int cr, uint8_t& r, uint8_t& g, uint8_t& b) {
  const hdr_vectorscope::PanePlotGeometry plot = hdr_vectorscope::pane_plot_geometry(pane_width, pane_height);
  const int px = (cb * std::max(0, plot.plot_w - 1)) / (hdr_vectorscope::kAxisBins - 1);
  const int py = (cr * std::max(0, plot.plot_h - 1)) / (hdr_vectorscope::kAxisBins - 1);
  const int x = pane_x0 + plot.plot_x + px;
  const int y = plot.plot_y + py;
  if (x < 0 || y < 0 || x >= stride_width || y >= pane_height) {
    return false;
  }
  const size_t off = static_cast<size_t>(y) * static_cast<size_t>(stride_width) * 3 + static_cast<size_t>(x) * 3;
  if (off + 2 >= rgb.size()) {
    return false;
  }
  r = rgb[off];
  g = rgb[off + 1];
  b = rgb[off + 2];
  return true;
}

bool near_hlg_blue_marker_pixel(const uint8_t r, const uint8_t g, const uint8_t b) {
  return std::abs(static_cast<int>(r) - 72) <= 28 && std::abs(static_cast<int>(g) - 140) <= 28 && static_cast<int>(b) >= 228;
}

bool is_peak_density_trace_pixel(const uint8_t r, const uint8_t g, const uint8_t b) {
  return static_cast<int>(r) >= 248 && static_cast<int>(g) >= 248 && std::abs(static_cast<int>(r) - static_cast<int>(g)) <= 6;
}

void count_hlg_blue_outline_pixels(const std::vector<uint8_t>& rgb, const int stride_width, const int pane_height, const int pane_x0, const int pane_width, int& marker_like, int& pure_density) {
  marker_like = 0;
  pure_density = 0;
  const hdr_vectorscope::PanePlotGeometry plot = hdr_vectorscope::pane_plot_geometry(pane_width, pane_height);
  const auto markers = hdr_vectorscope::reference_markers_for_transfer(AVCOL_TRC_ARIB_STD_B67);
  const auto& blue = markers[2];
  const int center_x = pane_x0 + plot.plot_x + (blue.cb * std::max(0, plot.plot_w - 1)) / (hdr_vectorscope::kAxisBins - 1);
  const int center_y = plot.plot_y + (blue.cr * std::max(0, plot.plot_h - 1)) / (hdr_vectorscope::kAxisBins - 1);
  for (int dy = -3; dy <= 3; ++dy) {
    for (int dx = -3; dx <= 3; ++dx) {
      const int manhattan = std::abs(dx) + std::abs(dy);
      if (manhattan < 2 || manhattan > 3) {
        continue;
      }
      const int x = center_x + dx;
      const int y = center_y + dy;
      if (x < 0 || y < 0 || x >= stride_width || y >= pane_height) {
        continue;
      }
      const size_t off = static_cast<size_t>(y) * static_cast<size_t>(stride_width) * 3 + static_cast<size_t>(x) * 3;
      if (off + 2 >= rgb.size()) {
        continue;
      }
      const uint8_t r = rgb[off];
      const uint8_t g = rgb[off + 1];
      const uint8_t bch = rgb[off + 2];
      if (is_peak_density_trace_pixel(r, g, bch)) {
        ++pure_density;
      } else if (near_hlg_blue_marker_pixel(r, g, bch) ||
                 (static_cast<int>(bch) > static_cast<int>(r) + 16 && static_cast<int>(g) > static_cast<int>(r) + 24)) {
        ++marker_like;
      }
    }
  }
}

int test_reference_marker_hit_visible() {
  constexpr int kPaneW = 160;
  constexpr int kPaneH = 240;
  constexpr int kCb = 107;
  constexpr int kCr = 54;
  hdr_vectorscope::VectorscopeData hit;
  hit.left.availability = hdr_vectorscope::PaneAvailability::Supported;
  hit.left.ensure_bins();
  const size_t idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(kCb, kCr));
  hit.left.bins[idx] = 80000;
  hit.left.valid_total = 80000;
  hit.right.availability = hdr_vectorscope::PaneAvailability::Supported;
  hit.right.ensure_bins();
  hdr_vectorscope::VectorscopeData miss;
  miss.left.availability = hdr_vectorscope::PaneAvailability::Supported;
  miss.left.ensure_bins();
  miss.left.bins[0] = 80000;
  miss.left.valid_total = 80000;
  miss.right.availability = hdr_vectorscope::PaneAvailability::Supported;
  miss.right.ensure_bins();
  std::vector<uint8_t> hit_rgb;
  std::vector<uint8_t> miss_rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::string title;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(hit, kPaneW, kPaneH, hit_rgb, layout, title, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084)) {
    return fail("hit bitmap build");
  }
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(miss, kPaneW, kPaneH, miss_rgb, layout, title, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084)) {
    return fail("miss bitmap build");
  }
  uint8_t hit_r = 0;
  uint8_t hit_g = 0;
  uint8_t hit_b = 0;
  uint8_t miss_r = 0;
  uint8_t miss_g = 0;
  uint8_t miss_b = 0;
  if (!rgb_at_grid_bin(hit_rgb, layout.out_width, kPaneH, layout.left_pane_x, kPaneW, kCb, kCr, hit_r, hit_g, hit_b) ||
      !rgb_at_grid_bin(miss_rgb, layout.out_width, kPaneH, layout.left_pane_x, kPaneW, kCb, kCr, miss_r, miss_g, miss_b)) {
    return fail("marker center RGB probe failed");
  }
  const int hit_luma = std::max({static_cast<int>(hit_r), static_cast<int>(hit_g), static_cast<int>(hit_b)});
  const int miss_luma = std::max({static_cast<int>(miss_r), static_cast<int>(miss_g), static_cast<int>(miss_b)});
  if (hit_luma <= 160) {
    return fail("density must remain visible at reference marker center when bin hits target");
  }
  if (miss_luma >= hit_luma / 2) {
    return fail("empty reference target must stay darker than a hit at the marker center");
  }
  return EXIT_SUCCESS;
}

int test_reference_marker_outline_density_visible() {
  constexpr int kPaneW = 160;
  constexpr int kPaneH = 110;
  constexpr int kCb = 218;
  constexpr int kCr = 135;
  hdr_vectorscope::VectorscopeData hit;
  hit.right.availability = hdr_vectorscope::PaneAvailability::Supported;
  hit.right.ensure_bins();
  const size_t idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(kCb, kCr));
  hit.right.bins[idx] = 80000;
  hit.right.valid_total = 80000;
  hit.left.availability = hdr_vectorscope::PaneAvailability::Supported;
  hit.left.ensure_bins();
  hdr_vectorscope::VectorscopeData miss;
  miss.right.availability = hdr_vectorscope::PaneAvailability::Supported;
  miss.right.ensure_bins();
  miss.right.bins[0] = 80000;
  miss.right.valid_total = 80000;
  miss.left.availability = hdr_vectorscope::PaneAvailability::Supported;
  miss.left.ensure_bins();
  std::vector<uint8_t> hit_rgb;
  std::vector<uint8_t> miss_rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::string title;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(hit, kPaneW, kPaneH, hit_rgb, layout, title, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67)) {
    return fail("outline hit bitmap build");
  }
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(miss, kPaneW, kPaneH, miss_rgb, layout, title, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67)) {
    return fail("outline miss bitmap build");
  }
  uint8_t hit_r = 0;
  uint8_t hit_g = 0;
  uint8_t hit_b = 0;
  uint8_t miss_r = 0;
  uint8_t miss_g = 0;
  uint8_t miss_b = 0;
  if (!rgb_at_grid_bin(hit_rgb, layout.out_width, kPaneH, layout.right_pane_x, kPaneW, kCb, kCr, hit_r, hit_g, hit_b) ||
      !rgb_at_grid_bin(miss_rgb, layout.out_width, kPaneH, layout.right_pane_x, kPaneW, kCb, kCr, miss_r, miss_g, miss_b)) {
    return fail("outline intersection RGB probe failed");
  }
  if (!near_hlg_blue_marker_pixel(miss_r, miss_g, miss_b)) {
    return fail("HLG blue outline pixel must render the reference marker on miss");
  }
  if (is_peak_density_trace_pixel(hit_r, hit_g, hit_b)) {
    return fail("outline intersection must composite marker color with density, not peak-density gray alone");
  }
  if (static_cast<int>(hit_r) <= static_cast<int>(miss_r) + 16 || static_cast<int>(hit_g) <= static_cast<int>(miss_g) + 16) {
    return fail("outline intersection hit must brighten R/G from the density trace beyond marker-only miss");
  }
  if (hit_r == miss_r && hit_g == miss_g && hit_b == miss_b) {
    return fail("outline intersection hit must change RGB versus marker-only miss");
  }
  if (static_cast<int>(hit_b) + 8 < static_cast<int>(hit_r) || static_cast<int>(hit_g) + 8 < static_cast<int>(hit_r)) {
    return fail("outline intersection hit must keep blue-marker hue rather than neutral density gray");
  }
  return EXIT_SUCCESS;
}

int test_reference_marker_outline_identifiable_when_saturated() {
  constexpr int kPaneW = 160;
  constexpr int kPaneH = 110;
  hdr_vectorscope::VectorscopeData saturated;
  saturated.right.availability = hdr_vectorscope::PaneAvailability::Supported;
  saturated.right.ensure_bins();
  saturated.left.availability = hdr_vectorscope::PaneAvailability::Supported;
  saturated.left.ensure_bins();
  const auto markers = hdr_vectorscope::reference_markers_for_transfer(AVCOL_TRC_ARIB_STD_B67);
  const auto& blue = markers[2];
  for (int cr = blue.cr - 10; cr <= blue.cr + 10; ++cr) {
    for (int cb = blue.cb - 10; cb <= blue.cb + 10; ++cb) {
      if (cr < 0 || cr >= hdr_vectorscope::kAxisBins || cb < 0 || cb >= hdr_vectorscope::kAxisBins) {
        continue;
      }
      const size_t idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(cb, cr));
      saturated.right.bins[idx] = 80000;
      saturated.right.valid_total += 80000;
    }
  }
  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::string title;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(saturated, kPaneW, kPaneH, rgb, layout, title, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67)) {
    return fail("saturated outline bitmap build");
  }
  int marker_like = 0;
  int pure_density = 0;
  count_hlg_blue_outline_pixels(rgb, layout.out_width, kPaneH, layout.right_pane_x, kPaneW, marker_like, pure_density);
  if (marker_like < 4) {
    return fail("HLG blue outline must stay identifiable when density covers the full ring");
  }
  if (marker_like + pure_density < 8) {
    return fail("saturated outline regression must sample the HLG blue ring pixels");
  }
  return EXIT_SUCCESS;
}

int test_batch_table6_matches_oracle() {
  std::vector<uint16_t> rs;
  std::vector<uint16_t> gs;
  std::vector<uint16_t> bs;
  rs.reserve(576);
  gs.reserve(576);
  bs.reserve(576);
  for (int i = 0; i < kProjectionChunk - 6; ++i) {
    rs.push_back(static_cast<uint16_t>((i * 73 + 19) % 65536));
    gs.push_back(static_cast<uint16_t>((i * 41 + 29) % 65536));
    bs.push_back(static_cast<uint16_t>((i * 59 + 11) % 65536));
  }
  append_table6_boundary_samples(rs, gs, bs);
  if (rs.size() != static_cast<size_t>(kProjectionChunk)) {
    return fail("boundary samples must fill the first projection chunk");
  }
  for (size_t i = rs.size(); i < 512 + static_cast<size_t>(kProjectionChunk); ++i) {
    rs.push_back(static_cast<uint16_t>((i * 73 + 19) % 65536));
    gs.push_back(static_cast<uint16_t>((i * 41 + 29) % 65536));
    bs.push_back(static_cast<uint16_t>((i * 59 + 11) % 65536));
  }
  std::vector<uint32_t> bins(rs.size());
  hdr_vectorscope::project_rgb48_batch_table6(rs.data(), gs.data(), bs.data(), static_cast<int>(rs.size()), bins.data());
  for (size_t i = 0; i < rs.size(); ++i) {
    const GridCoord o = oracle_project_rational(rs[i], gs[i], bs[i]);
    const uint32_t expect = static_cast<uint32_t>(hdr_vectorscope::bin_index_from_grid(o.cb, o.cr));
    if (bins[i] != expect) {
      return fail("batch Table 6 must match independent rational oracle");
    }
  }
  return EXIT_SUCCESS;
}

int test_forced_worker_roi_shrink() {
  FrameHolder frame(17, 13, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < frame.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    for (int x = 0; x < frame.frame->width; ++x) {
      row[x * 3 + 0] = narrow10_to_rgb48(64 + x);
      row[x * 3 + 1] = narrow10_to_rgb48(64 + y);
      row[x * 3 + 2] = narrow10_to_rgb48(64);
    }
  }
  const auto full = hdr_luminance_waveform::shared_waveform_horizon(17, 13, 0, 0, 17, 13);
  const auto short_roi = hdr_luminance_waveform::shared_waveform_horizon(17, 13, 0, 0, 17, 2);
  hdr_vectorscope::PaneVectorscope reference;
  oracle_accumulate_pane(*frame.frame, short_roi, ConversionFit::Stretch, 17, 13, reference);
  hdr_vectorscope::PaneVectorscope forced;
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*frame.frame, short_roi, ConversionFit::Stretch, 17, 13, forced, 4);
  if (!panes_equal(reference, forced) || forced.valid_total != 17 * 2) {
    return fail("forced workers on short ROI must not retain stale partials");
  }
  (void)full;
  return EXIT_SUCCESS;
}

int test_clipped_padded_oracle_parity() {
  FrameHolder frame(21, 15, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < frame.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    for (int x = 0; x < frame.frame->width; ++x) {
      row[x * 3 + 0] = narrow10_to_rgb48(64 + ((x + y) % 700));
      row[x * 3 + 1] = narrow10_to_rgb48(64 + ((x * 3 + y) % 700));
      row[x * 3 + 2] = narrow10_to_rgb48(64 + ((x + y * 2) % 700));
    }
  }
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(21, 15, 3, 2, 14, 10);
  for (const int workers : {0, 1, 2, 3, 4}) {
    if (!accumulate_matches_oracle_reference(*frame.frame, horizon, ConversionFit::Stretch, 18, 12, workers)) {
      return fail("clipped padded ROI must match oracle for all worker counts");
    }
  }
  const auto native_horizon = hdr_luminance_waveform::shared_waveform_horizon(21, 15, 0, 0, 18, 12);
  if (!accumulate_matches_oracle_reference(*frame.frame, native_horizon, ConversionFit::Native, 18, 12, 4)) {
    return fail("native-fit padded canvas must match oracle");
  }
  return EXIT_SUCCESS;
}

int test_transfer_tag_does_not_change_bins() {
  const uint16_t r = narrow10_to_rgb48(573);
  const uint16_t g = narrow10_to_rgb48(64);
  const uint16_t b = narrow10_to_rgb48(64);
  FrameHolder pq(2, 2, AVCOL_TRC_SMPTE2084);
  FrameHolder hlg(2, 2, AVCOL_TRC_ARIB_STD_B67);
  pq.fill_rgb(r, g, b);
  hlg.fill_rgb(r, g, b);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(2, 2, 0, 0, 2, 2);
  hdr_vectorscope::PaneVectorscope pq_pane;
  hdr_vectorscope::PaneVectorscope hlg_pane;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, horizon, ConversionFit::Stretch, 2, 2, pq_pane);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*hlg.frame, horizon, ConversionFit::Stretch, 2, 2, hlg_pane);
  if (!panes_equal(pq_pane, hlg_pane)) {
    return fail("identical RGB48 with PQ vs HLG tags must match bins");
  }
  return EXIT_SUCCESS;
}

int test_worker_parity() {
  FrameHolder frame(17, 13, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < frame.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    for (int x = 0; x < frame.frame->width; ++x) {
      const uint16_t r = narrow10_to_rgb48(64 + (x * 37 + y * 11) % 800);
      const uint16_t g = narrow10_to_rgb48(64 + (x * 19 + y * 23) % 800);
      const uint16_t b = narrow10_to_rgb48(64 + (x * 29 + y * 7) % 800);
      row[x * 3 + 0] = r;
      row[x * 3 + 1] = g;
      row[x * 3 + 2] = b;
    }
  }
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(17, 13, 0, 0, 17, 13);
  for (int workers : {0, 1, 2, 3, 4}) {
    if (!accumulate_matches_oracle_reference(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, workers)) {
      return fail("worker count must match independent oracle");
    }
  }
  if (!accumulate_matches_oracle_reference(*frame.frame, horizon, ConversionFit::Native, 17, 13, 0)) {
    return fail("automatic workers on native-fit frame must match oracle");
  }
  FrameHolder neutral(64, 64, AVCOL_TRC_SMPTE2084);
  neutral.fill_rgb(32768, 32768, 32768);
  const auto neutral_horizon = hdr_luminance_waveform::shared_waveform_horizon(64, 64, 0, 0, 64, 64);
  hdr_vectorscope::PaneVectorscope collision;
  oracle_accumulate_pane(*neutral.frame, neutral_horizon, ConversionFit::Stretch, 64, 64, collision);
  if (collision.valid_total != 64 * 64 || collision.bins[hdr_vectorscope::bin_index_from_grid(128, 128)] != collision.valid_total) {
    return fail("neutral frame must high-collide in one bin");
  }
  return EXIT_SUCCESS;
}

int test_mixed_sdr_hdr() {
  FrameHolder hdr(8, 8, AVCOL_TRC_SMPTE2084);
  FrameHolder sdr(8, 8, AVCOL_TRC_BT709, AVCOL_PRI_BT709);
  hdr.fill_rgb(narrow10_to_rgb48(721), narrow10_to_rgb48(64), narrow10_to_rgb48(64));
  sdr.fill_rgb(65535, 0, 0);
  hdr_vectorscope::VectorscopeData data;
  hdr_vectorscope::compute_vectorscope_data(*hdr.frame, *sdr.frame, ConversionFit::Stretch, 8, 8, 8, 8, 0, 0, 8, 8, data);
  if (data.left.availability != hdr_vectorscope::PaneAvailability::Supported || data.left.valid_total == 0) {
    return fail("HDR pane must accumulate");
  }
  if (data.right.availability != hdr_vectorscope::PaneAvailability::Unsupported) {
    return fail("SDR pane must be unavailable");
  }
  hdr_vectorscope::compute_vectorscope_data(*sdr.frame, *hdr.frame, ConversionFit::Stretch, 8, 8, 8, 8, 0, 0, 8, 8, data);
  if (data.left.availability != hdr_vectorscope::PaneAvailability::Unsupported || data.right.availability != hdr_vectorscope::PaneAvailability::Supported) {
    return fail("mixed order must gate each pane independently");
  }
  FrameHolder bt2020_sdr(8, 8, AVCOL_TRC_BT709, AVCOL_PRI_BT2020);
  bt2020_sdr.fill_rgb(65535, 0, 0);
  hdr_vectorscope::compute_vectorscope_data(*hdr.frame, *bt2020_sdr.frame, ConversionFit::Stretch, 8, 8, 8, 8, 0, 0, 8, 8, data);
  if (data.right.availability != hdr_vectorscope::PaneAvailability::Unsupported ||
      data.right.unavailable_reason.find("SDR transfer") == std::string::npos) {
    return fail("BT.2020 SDR transfer must be unavailable without treating code values as HDR");
  }
  return EXIT_SUCCESS;
}

void fill_yuv420p10_plane(uint16_t* data, const int pitch_elems, const int w, const int h, const int sample10) {
  const uint16_t value = static_cast<uint16_t>(sample10 & 0x3FF);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      data[y * pitch_elems + x] = value;
    }
  }
}

void fill_yuv420p10_source_patch(AVFrame* yuv, const int y10, const int u10, const int v10, const AVColorRange range) {
  fill_yuv420p10_plane(reinterpret_cast<uint16_t*>(yuv->data[0]), yuv->linesize[0] / 2, yuv->width, yuv->height, y10);
  fill_yuv420p10_plane(reinterpret_cast<uint16_t*>(yuv->data[1]), yuv->linesize[1] / 2, yuv->width / 2, yuv->height / 2, u10);
  fill_yuv420p10_plane(reinterpret_cast<uint16_t*>(yuv->data[2]), yuv->linesize[2] / 2, yuv->width / 2, yuv->height / 2, v10);
  yuv->color_range = range;
  yuv->color_primaries = AVCOL_PRI_BT2020;
  yuv->color_trc = AVCOL_TRC_SMPTE2084;
  yuv->colorspace = AVCOL_SPC_BT2020_NCL;
}

bool encode_rgb48_to_yuv420p10(AVFrame* yuv, const uint16_t r, const uint16_t g, const uint16_t b, const bool mpeg_limited) {
  AVFrame* rgb = av_frame_alloc();
  rgb->width = yuv->width;
  rgb->height = yuv->height;
  rgb->format = AV_PIX_FMT_RGB48LE;
  rgb->color_primaries = AVCOL_PRI_BT2020;
  rgb->color_trc = AVCOL_TRC_SMPTE2084;
  rgb->color_range = AVCOL_RANGE_JPEG;
  if (av_frame_get_buffer(rgb, 32) < 0) {
    av_frame_free(&rgb);
    return false;
  }
  for (int row_y = 0; row_y < rgb->height; ++row_y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(rgb->data[0] + row_y * rgb->linesize[0]);
    for (int col = 0; col < rgb->width; ++col) {
      row[col * 3 + 0] = r;
      row[col * 3 + 1] = g;
      row[col * 3 + 2] = b;
    }
  }
  SwsContext* ctx = sws_getContext(rgb->width, rgb->height, AV_PIX_FMT_RGB48LE, yuv->width, yuv->height, AV_PIX_FMT_YUV420P10LE, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (ctx == nullptr) {
    av_frame_free(&rgb);
    return false;
  }
  const int* coeffs = sws_getCoefficients(SWS_CS_BT2020);
  const int dst_range = mpeg_limited ? 0 : 1;
  sws_setColorspaceDetails(ctx, coeffs, 1, coeffs, dst_range, 0, 1 << 16, 1 << 16);
  const int ret = sws_scale(ctx, rgb->data, rgb->linesize, 0, rgb->height, yuv->data, yuv->linesize);
  sws_freeContext(ctx);
  av_frame_free(&rgb);
  if (ret <= 0) {
    return false;
  }
  yuv->color_range = mpeg_limited ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG;
  yuv->color_primaries = AVCOL_PRI_BT2020;
  yuv->color_trc = AVCOL_TRC_SMPTE2084;
  yuv->colorspace = AVCOL_SPC_BT2020_NCL;
  return true;
}

bool read_yuv420p10_center_codes(const AVFrame* yuv, int& y10, int& u10, int& v10) {
  if (yuv->format != AV_PIX_FMT_YUV420P10LE) {
    return false;
  }
  const auto* yplane = reinterpret_cast<const uint16_t*>(yuv->data[0]);
  const auto* uplane = reinterpret_cast<const uint16_t*>(yuv->data[1]);
  const auto* vplane = reinterpret_cast<const uint16_t*>(yuv->data[2]);
  y10 = static_cast<int>(yplane[0] & 0x3FF);
  u10 = static_cast<int>(uplane[0] & 0x3FF);
  v10 = static_cast<int>(vplane[0] & 0x3FF);
  return true;
}

bool swscale_yuv_patch_center_to_rgb48(const int y10, const int u10, const int v10, const bool narrow, uint16_t& r, uint16_t& g, uint16_t& b) {
  constexpr int kW = 4;
  constexpr int kH = 4;
  AVFrame* yuv = av_frame_alloc();
  yuv->width = kW;
  yuv->height = kH;
  yuv->format = AV_PIX_FMT_YUV420P10LE;
  if (av_image_alloc(yuv->data, yuv->linesize, kW, kH, AV_PIX_FMT_YUV420P10LE, 32) < 0) {
    av_frame_free(&yuv);
    return false;
  }
  fill_yuv420p10_source_patch(yuv, y10, u10, v10, narrow ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG);
  AVFrame* rgb = av_frame_alloc();
  rgb->width = kW;
  rgb->height = kH;
  rgb->format = AV_PIX_FMT_RGB48LE;
  rgb->color_primaries = AVCOL_PRI_BT2020;
  rgb->color_trc = AVCOL_TRC_SMPTE2084;
  rgb->color_range = AVCOL_RANGE_JPEG;
  if (av_frame_get_buffer(rgb, 32) < 0) {
    av_freep(&yuv->data[0]);
    av_frame_free(&yuv);
    av_frame_free(&rgb);
    return false;
  }
  SwsContext* ctx = sws_getContext(kW, kH, AV_PIX_FMT_YUV420P10LE, kW, kH, AV_PIX_FMT_RGB48LE, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (ctx == nullptr) {
    av_freep(&yuv->data[0]);
    av_frame_free(&yuv);
    av_frame_free(&rgb);
    return false;
  }
  const int* coeffs = sws_getCoefficients(SWS_CS_BT2020);
  const int src_range = narrow ? 0 : 1;
  sws_setColorspaceDetails(ctx, coeffs, src_range, coeffs, 1, 0, 1 << 16, 1 << 16);
  if (sws_scale(ctx, yuv->data, yuv->linesize, 0, kH, rgb->data, rgb->linesize) <= 0) {
    sws_freeContext(ctx);
    av_freep(&yuv->data[0]);
    av_frame_free(&yuv);
    av_frame_free(&rgb);
    return false;
  }
  sws_freeContext(ctx);
  const auto* px = reinterpret_cast<const uint16_t*>(rgb->data[0]);
  r = px[0];
  g = px[1];
  b = px[2];
  av_freep(&yuv->data[0]);
  av_frame_free(&yuv);
  av_frame_free(&rgb);
  return true;
}

constexpr int kConverterGridTolerance = 2;

void peak_grid_bin(const hdr_vectorscope::PaneVectorscope& pane, int& cb, int& cr) {
  cb = 0;
  cr = 0;
  uint64_t peak = 0;
  for (int grid_cr = 0; grid_cr < hdr_vectorscope::kAxisBins; ++grid_cr) {
    for (int grid_cb = 0; grid_cb < hdr_vectorscope::kAxisBins; ++grid_cb) {
      const size_t idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(grid_cb, grid_cr));
      if (pane.bins[idx] > peak) {
        peak = pane.bins[idx];
        cb = grid_cb;
        cr = grid_cr;
      }
    }
  }
}

int compare_converter_frame_to_oracle(AVFrame* rgb) {
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(rgb->width, rgb->height, 0, 0, rgb->width, rgb->height);
  hdr_vectorscope::PaneVectorscope reference;
  hdr_vectorscope::PaneVectorscope converted;
  oracle_accumulate_pane(*rgb, horizon, ConversionFit::Stretch, rgb->width, rgb->height, reference);
  hdr_vectorscope::accumulate_pane_vectorscope_optimized(*rgb, horizon, ConversionFit::Stretch, rgb->width, rgb->height, converted);
  if (reference.valid_total == 0 || converted.valid_total == 0) {
    return fail("converter chroma must accumulate");
  }
  if (!panes_equal(reference, converted) || !bins_sum_to_valid(converted)) {
    return fail("converter density arrays must match oracle on converted RGB48");
  }
  return EXIT_SUCCESS;
}

int test_format_converter_yuv_patch_pins() {
  constexpr int kW = 4;
  constexpr int kH = 4;
  const struct Patch {
    int y10;
    int u10;
    int v10;
    bool narrow;
  } patches[] = {
      {198, 439, 773, true},
      {156, 429, 809, false},
  };
  for (const auto& p : patches) {
    AVFrame* encoded = av_frame_alloc();
    encoded->width = kW;
    encoded->height = kH;
    encoded->format = AV_PIX_FMT_YUV420P10LE;
    if (av_image_alloc(encoded->data, encoded->linesize, kW, kH, AV_PIX_FMT_YUV420P10LE, 32) < 0) {
      return fail("encoded yuv alloc");
    }
    fill_yuv420p10_source_patch(encoded, p.y10, p.u10, p.v10, p.narrow ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG);
    int pinned_y10 = 0;
    int pinned_u10 = 0;
    int pinned_v10 = 0;
    if (!read_yuv420p10_center_codes(encoded, pinned_y10, pinned_u10, pinned_v10)) {
      return fail("read encoded yuv");
    }
    if (pinned_y10 != p.y10 || pinned_u10 != p.u10 || pinned_v10 != p.v10) {
      return fail("pinned YUV codes must round-trip through YUV420P10LE packing");
    }
    av_freep(&encoded->data[0]);
    av_frame_free(&encoded);

    AVFrame* direct = av_frame_alloc();
    direct->width = kW;
    direct->height = kH;
    direct->format = AV_PIX_FMT_YUV420P10LE;
    if (av_image_alloc(direct->data, direct->linesize, kW, kH, AV_PIX_FMT_YUV420P10LE, 32) < 0) {
      return fail("direct yuv alloc");
    }
    fill_yuv420p10_source_patch(direct, pinned_y10, pinned_u10, pinned_v10, p.narrow ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG);
    int y10 = 0;
    int u10 = 0;
    int v10 = 0;
    if (!read_yuv420p10_center_codes(direct, y10, u10, v10)) {
      return fail("read direct yuv");
    }
    if (y10 != pinned_y10 || u10 != pinned_u10 || v10 != pinned_v10) {
      return fail("independently pinned YUV codes must populate the patch planes");
    }
    av_freep(&direct->data[0]);
    av_frame_free(&direct);
  }
  return EXIT_SUCCESS;
}

int test_format_converter_chroma_patch() {
  constexpr int kW = 16;
  constexpr int kH = 8;
  const struct Case {
    int y10;
    int u10;
    int v10;
    bool narrow;
    int expect_cb;
    int expect_cr;
  } cases[] = {
      // BT.2111 PQ ~58% red: independent YUV pins (libswscale BT.2020 PQ encode, YUV420P10LE LSB packing).
      {198, 439, 773, true, 107, 54},
      {156, 429, 809, false, 107, 54},
  };
  for (const auto& c : cases) {
    AVFrame* yuv = av_frame_alloc();
    yuv->width = kW;
    yuv->height = kH;
    yuv->format = AV_PIX_FMT_YUV420P10LE;
    if (av_image_alloc(yuv->data, yuv->linesize, kW, kH, AV_PIX_FMT_YUV420P10LE, 32) < 0) {
      return fail("yuv alloc");
    }
    fill_yuv420p10_source_patch(yuv, c.y10, c.u10, c.v10, c.narrow ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG);
    const AVColorRange range = c.narrow ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG;
    FormatConverter converter(kW, kH, kW, kH, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT2020_NCL, range, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
    AVFrame* rgb = av_frame_alloc();
    if (av_image_alloc(rgb->data, rgb->linesize, kW, kH, AV_PIX_FMT_RGB48LE, 32) < 0) {
      return fail("rgb alloc");
    }
    rgb->width = kW;
    rgb->height = kH;
    rgb->format = AV_PIX_FMT_RGB48LE;
    converter(yuv, rgb);
    if (rgb->color_primaries != AVCOL_PRI_BT2020 || rgb->color_trc != AVCOL_TRC_SMPTE2084 || rgb->color_range != AVCOL_RANGE_JPEG) {
      return fail("FormatConverter must preserve BT.2020 PQ metadata on RGB48 output");
    }
    if (compare_converter_frame_to_oracle(rgb) != EXIT_SUCCESS) {
      return EXIT_FAILURE;
    }
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kW, kH, 0, 0, kW, kH);
    hdr_vectorscope::PaneVectorscope converted;
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(*rgb, horizon, ConversionFit::Stretch, kW, kH, converted);
    const uint16_t* rgb_px = reinterpret_cast<const uint16_t*>(rgb->data[0]);
    const GridCoord converted_oracle = oracle_project_rational(rgb_px[0], rgb_px[1], rgb_px[2]);
    int peak_cb = 0;
    int peak_cr = 0;
    peak_grid_bin(converted, peak_cb, peak_cr);
    if (peak_cb != converted_oracle.cb || peak_cr != converted_oracle.cr) {
      return fail("converter peak bin must match rational oracle on converted RGB48 center");
    }
    uint16_t ref_r = 0;
    uint16_t ref_g = 0;
    uint16_t ref_b = 0;
    if (!swscale_yuv_patch_center_to_rgb48(c.y10, c.u10, c.v10, c.narrow, ref_r, ref_g, ref_b)) {
      return fail("swscale yuv reference decode");
    }
    const GridCoord swscale_oracle = oracle_project_rational(ref_r, ref_g, ref_b);
    if (std::abs(converted_oracle.cb - swscale_oracle.cb) > kConverterGridTolerance || std::abs(converted_oracle.cr - swscale_oracle.cr) > kConverterGridTolerance) {
      return fail("FormatConverter center chroma must stay within YUV quant tolerance of swscale reference");
    }
    if (std::abs(converted_oracle.cb - c.expect_cb) > kConverterGridTolerance || std::abs(converted_oracle.cr - c.expect_cr) > kConverterGridTolerance) {
      return fail("converted patch must land on BT.2111 F2 bin within converter tolerance");
    }
    if (peak_cb != c.expect_cb || peak_cr != c.expect_cr) {
      return fail("F2 peak bin must match BT.2111 reference for pinned YUV patch");
    }
    av_freep(&yuv->data[0]);
    av_frame_free(&yuv);
    av_freep(&rgb->data[0]);
    av_frame_free(&rgb);
  }
  return EXIT_SUCCESS;
}

double median_double(std::vector<double> samples) {
  if (samples.empty()) {
    return 0.0;
  }
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

int64_t median_us(const std::vector<int64_t>& samples) {
  if (samples.empty()) {
    return 0;
  }
  std::vector<int64_t> sorted = samples;
  std::sort(sorted.begin(), sorted.end());
  return sorted[sorted.size() / 2];
}

int median_int(std::vector<int> samples) {
  if (samples.empty()) {
    return 0;
  }
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

int64_t spread_us(const std::vector<int64_t>& samples) {
  if (samples.empty()) {
    return 0;
  }
  return *std::max_element(samples.begin(), samples.end()) - *std::min_element(samples.begin(), samples.end());
}

void fill_chroma_scene(FrameHolder& holder, const unsigned seed) {
  for (int y = 0; y < holder.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(holder.frame->data[0] + y * holder.frame->linesize[0]);
    for (int x = 0; x < holder.frame->width; ++x) {
      const int phase = static_cast<int>(x) + static_cast<int>(y) * 17 + static_cast<int>(seed) * 131;
      const int r10 = 64 + (phase * 53 + seed * 7) % 877;
      const int g10 = 64 + (phase * 71 + seed * 11) % 877;
      const int b10 = 64 + (phase * 97 + seed * 13) % 877;
      row[x * 3 + 0] = narrow10_to_rgb48(r10);
      row[x * 3 + 1] = narrow10_to_rgb48(g10);
      row[x * 3 + 2] = narrow10_to_rgb48(b10);
    }
  }
}

size_t nonempty_bin_count(const hdr_vectorscope::PaneVectorscope& pane) {
  size_t used = 0;
  if (!pane.bins_allocated()) {
    return 0;
  }
  for (uint64_t c : pane.bins) {
    if (c != 0) {
      ++used;
    }
  }
  return used;
}

int run_benchmark() {
  constexpr int kWarmup = 2;
  constexpr int kTimed = 5;
  std::cout << "HDR vectorscope CPU benchmark (both panes, 3840x2160)\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";
  std::cout << "baseline=accumulate_pane_vectorscope_serial_row_scan candidate=accumulate_pane_vectorscope_optimized\n";
  const int sizes[][2]{{3840, 2160}};
  for (const auto& size : sizes) {
    for (const auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67}) {
      FrameHolder left(size[0], size[1], trc);
      FrameHolder right(size[0], size[1], trc);
      fill_chroma_scene(left, 1);
      fill_chroma_scene(right, 2);
      const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(size[0], size[1], 0, 0, size[0], size[1]);
      hdr_vectorscope::PaneVectorscope probe;
      hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], probe);
      if (nonempty_bin_count(probe) < 64) {
        return fail("chroma benchmark fixture must spread density across many bins");
      }
      hdr_vectorscope::PaneVectorscope serial_l;
      hdr_vectorscope::PaneVectorscope serial_r;
      hdr_vectorscope::PaneVectorscope opt_l;
      hdr_vectorscope::PaneVectorscope opt_r;
      for (int i = 0; i < kWarmup; ++i) {
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], serial_l);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], opt_r);
      }
      std::vector<int64_t> serial_us;
      std::vector<int64_t> opt_us;
      for (int i = 0; i < kTimed; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], serial_l);
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], serial_r);
        serial_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        const auto u0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], opt_l);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], opt_r);
        opt_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - u0).count());
      }
      if (!panes_equal(serial_l, opt_l) || !panes_equal(serial_r, opt_r)) {
        return fail("benchmark paths disagree");
      }
      FrameHolder neutral_left(size[0], size[1], trc);
      FrameHolder neutral_right(size[0], size[1], trc);
      neutral_left.fill_rgb(32768, 32768, 32768);
      neutral_right.fill_rgb(32768, 32768, 32768);
      hdr_vectorscope::PaneVectorscope neutral_serial_l;
      hdr_vectorscope::PaneVectorscope neutral_serial_r;
      hdr_vectorscope::PaneVectorscope neutral_opt_l;
      hdr_vectorscope::PaneVectorscope neutral_opt_r;
      std::vector<int64_t> neutral_serial_us;
      std::vector<int64_t> neutral_opt_us;
      for (int i = 0; i < kTimed; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*neutral_left.frame, horizon, ConversionFit::Stretch, size[0], size[1], neutral_serial_l);
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*neutral_right.frame, horizon, ConversionFit::Stretch, size[0], size[1], neutral_serial_r);
        neutral_serial_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        const auto u0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*neutral_left.frame, horizon, ConversionFit::Stretch, size[0], size[1], neutral_opt_l);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*neutral_right.frame, horizon, ConversionFit::Stretch, size[0], size[1], neutral_opt_r);
        neutral_opt_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - u0).count());
      }
      if (!panes_equal(neutral_serial_l, neutral_opt_l) || neutral_opt_l.bins[hdr_vectorscope::bin_index_from_grid(128, 128)] != neutral_opt_l.valid_total) {
        return fail("neutral collision paths must agree");
      }
      const char* label = trc == AVCOL_TRC_SMPTE2084 ? "PQ" : "HLG";
      std::cout << size[0] << "x" << size[1] << " " << label << " serial_median_us=" << median_us(serial_us) << " serial_spread_us=" << spread_us(serial_us)
                << " optimized_median_us=" << median_us(opt_us) << " optimized_spread_us=" << spread_us(opt_us) << " neutral_serial_median_us=" << median_us(neutral_serial_us)
                << " neutral_optimized_median_us=" << median_us(neutral_opt_us) << "\n";
    }
  }
  return EXIT_SUCCESS;
}

int64_t percentile_us(const std::vector<int64_t>& samples, const double p) {
  if (samples.empty()) {
    return 0;
  }
  std::vector<int64_t> sorted = samples;
  std::sort(sorted.begin(), sorted.end());
  const size_t idx = static_cast<size_t>(std::min(1.0, std::max(0.0, p)) * static_cast<double>(sorted.size() - 1));
  return sorted[idx];
}

int run_contention() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();
  constexpr int kWidth = 3840;
  constexpr int kHeight = 2160;
  FrameHolder left(kWidth, kHeight, AVCOL_TRC_SMPTE2084);
  FrameHolder right(kWidth, kHeight, AVCOL_TRC_SMPTE2084);
  fill_chroma_scene(left, 1);
  fill_chroma_scene(right, 2);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
  RowWorkers upload_pool;
  hdr_color::SdrUploadLut sdr_lut;
  hdr_native_fp16_upload::StagingBuffer staging;
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.scrgb_content_white_nits = hdr_color::platform_scrgb_content_white_nits();
  ctx.sdr_white_nits = hdr_color::kDefaultSdrWhiteNits;
  ctx.sdr_lut = &sdr_lut;
  ctx.row_workers = &upload_pool;
  const SDL_Rect roi{0, 0, kWidth, kHeight};
  sdr_lut.select(AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, ctx.scrgb_content_white_nits, ctx.sdr_white_nits);
  constexpr int kWindowMs = 3000;
  constexpr int64_t kIntervalUs = 250000;
  struct Mode {
    const char* label;
    bool histogram;
    bool waveform;
    bool vectorscope;
  };
  const Mode modes[] = {{"staging_only", false, false, false}, {"F1+F3", true, true, false}, {"F2", false, false, true}, {"F1+F2+F3", true, true, true}};
  constexpr int kContentionRepeats = 3;
  std::cout << "HDR vectorscope playback contention (3840x2160 PQ, FP16 stage_region)\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << " repeats=" << kContentionRepeats << "\n";
  for (const auto& mode : modes) {
    const std::array<bool, 2> vec_serial_modes{{true, false}};
    const int serial_variants = mode.vectorscope ? 2 : 1;
    for (int variant = 0; variant < serial_variants; ++variant) {
      const bool serial = mode.vectorscope ? vec_serial_modes[static_cast<size_t>(variant)] : false;
      std::vector<double> pairs_per_s_samples;
      std::vector<int64_t> staging_p95_samples;
      std::vector<int64_t> scope_median_samples;
      std::vector<int> scope_job_counts;
      for (int repeat = 0; repeat < kContentionRepeats; ++repeat) {
        std::atomic<bool> run{true};
        std::vector<int64_t> pair_us;
        std::vector<int64_t> scope_us;
        std::chrono::steady_clock::time_point staging_begin{};
        std::chrono::steady_clock::time_point staging_end{};
        std::thread staging_thread([&]() {
          while (run.load(std::memory_order_relaxed)) {
            const auto begin = std::chrono::steady_clock::now();
            (void)hdr_native_fp16_upload::stage_region(staging, kWidth, kHeight, *left.frame, roi, false, ctx);
            (void)hdr_native_fp16_upload::stage_region(staging, kWidth, kHeight, *right.frame, roi, false, ctx);
            const auto end = std::chrono::steady_clock::now();
            if (pair_us.empty()) {
              staging_begin = begin;
            }
            staging_end = end;
            pair_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count());
          }
        });
        std::thread scope_thread([&]() {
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
            const auto t0 = std::chrono::steady_clock::now();
            if (mode.waveform) {
              std::vector<uint8_t> rgb;
              hdr_luminance_waveform::HstackLayout layout;
              std::string title;
              hdr_luminance_waveform::build_hstack_waveform_bitmap(*left.frame, *right.frame, ConversionFit::Stretch, kWidth, kHeight, kWidth, kHeight, 0, 0, kWidth, kHeight, 512, 256, rgb, layout,
                                                                   title);
            }
            if (mode.histogram) {
              hdr_luminance_histogram::PaneHistogram h0;
              hdr_luminance_histogram::PaneHistogram h1;
              hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, AVCOL_TRC_SMPTE2084, h0);
              hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, AVCOL_TRC_SMPTE2084, h1);
            }
            if (mode.vectorscope) {
              hdr_vectorscope::PaneVectorscope v0;
              hdr_vectorscope::PaneVectorscope v1;
              if (serial) {
                hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, v0);
                hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, v1);
              } else {
                hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, v0);
                hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, v1);
              }
            }
            if (mode.histogram || mode.waveform || mode.vectorscope) {
              scope_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
            }
          }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(kWindowMs));
        run.store(false, std::memory_order_relaxed);
        staging_thread.join();
        scope_thread.join();
        const int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(staging_end - staging_begin).count();
        const double pairs_per_s = elapsed_us > 0 ? static_cast<double>(pair_us.size()) / (static_cast<double>(elapsed_us) / 1000000.0) : 0.0;
        pairs_per_s_samples.push_back(pairs_per_s);
        staging_p95_samples.push_back(percentile_us(pair_us, 0.95));
        scope_median_samples.push_back(scope_us.empty() ? 0 : median_us(scope_us));
        scope_job_counts.push_back(static_cast<int>(scope_us.size()));
      }
      const int scope_jobs_median = median_int(scope_job_counts);
      const int scope_jobs_spread = scope_job_counts.empty() ? 0 : *std::max_element(scope_job_counts.begin(), scope_job_counts.end()) - *std::min_element(scope_job_counts.begin(), scope_job_counts.end());
      std::cout << mode.label << " vectorscope=" << (mode.vectorscope ? (serial ? "serial" : "parallel") : "n/a") << " pairs_per_s_median=" << median_double(pairs_per_s_samples)
                << " pairs_per_s_spread=" << (pairs_per_s_samples.empty() ? 0.0 : *std::max_element(pairs_per_s_samples.begin(), pairs_per_s_samples.end()) - *std::min_element(pairs_per_s_samples.begin(), pairs_per_s_samples.end()))
                << " staging_p95_median_us=" << median_us(staging_p95_samples) << " staging_p95_spread_us=" << spread_us(staging_p95_samples) << " scope_jobs_median=" << scope_jobs_median
                << " scope_jobs_spread=" << scope_jobs_spread << " scope_median_us=" << median_us(scope_median_samples)
                << " scope_median_spread_us=" << spread_us(scope_median_samples) << "\n";
    }
  }
  return EXIT_SUCCESS;
}

int test_output_masks() {
  FrameHolder frame(32, 32, AVCOL_TRC_SMPTE2084);
  frame.fill_rgb(32768, 32768, 32768);
  hdr_scope_job::NativeHdrWaveformJob job;
  job.epoch = 1;
  job.submit_seq = 1;
  job.roi_x = 0;
  job.roi_y = 0;
  job.roi_w = 32;
  job.roi_h = 32;
  job.fit = ConversionFit::Stretch;
  job.left_content_w = 32;
  job.left_content_h = 32;
  job.right_content_w = 32;
  job.right_content_h = 32;
  job.pane_width = 256;
  job.pane_height = 256;
  if (!hdr_scope_job::fill_frame_refs(job, frame.frame, frame.frame)) {
    return fail("fill_frame_refs");
  }
  const std::array<uint8_t, 8> masks{{
      0u,
      hdr_scope_job::kNativeHdrOutputWaveform,
      hdr_scope_job::kNativeHdrOutputHistogram,
      hdr_scope_job::kNativeHdrOutputVectorscope,
      static_cast<uint8_t>(hdr_scope_job::kNativeHdrOutputWaveform | hdr_scope_job::kNativeHdrOutputHistogram),
      static_cast<uint8_t>(hdr_scope_job::kNativeHdrOutputWaveform | hdr_scope_job::kNativeHdrOutputVectorscope),
      static_cast<uint8_t>(hdr_scope_job::kNativeHdrOutputHistogram | hdr_scope_job::kNativeHdrOutputVectorscope),
      static_cast<uint8_t>(hdr_scope_job::kNativeHdrOutputWaveform | hdr_scope_job::kNativeHdrOutputHistogram | hdr_scope_job::kNativeHdrOutputVectorscope),
  }};
  for (const uint8_t mask : masks) {
    job.output_mask = mask;
    hdr_scope_job::NativeHdrScopeCompleted completed;
    hdr_scope_job::compute_native_hdr_scope_job(job, completed);
    const bool wf = (mask & hdr_scope_job::kNativeHdrOutputWaveform) != 0;
    const bool hist = (mask & hdr_scope_job::kNativeHdrOutputHistogram) != 0;
    const bool vec = (mask & hdr_scope_job::kNativeHdrOutputVectorscope) != 0;
    if (wf != completed.waveform.ok) {
      return fail("waveform ok must follow mask bit");
    }
    if (hist != completed.histogram.ok) {
      return fail("histogram ok must follow mask bit");
    }
    if (vec != completed.vectorscope.ok) {
      return fail("vectorscope ok must follow mask bit");
    }
    if (vec && !completed.vectorscope.vectorscope_data_valid) {
      return fail("vectorscope data must be valid when requested");
    }
    if (!vec && completed.vectorscope.ok) {
      return fail("vectorscope must stay unset when mask bit clear");
    }
  }
  job.roi_w = 0;
  job.output_mask = hdr_scope_job::kNativeHdrOutputVectorscope;
  hdr_scope_job::NativeHdrScopeCompleted invalid;
  hdr_scope_job::compute_native_hdr_scope_job(job, invalid);
  if (invalid.vectorscope.ok) {
    return fail("invalid ROI must not produce vectorscope output");
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(const int argc, char** argv) {
  struct ReleaseWorkers {
    ~ReleaseWorkers() { hdr_vectorscope::release_vectorscope_row_workers(); }
  } release_workers;
  if (argc > 1 && std::string(argv[1]) == "--benchmark") {
    return run_benchmark();
  }
  if (argc > 1 && std::string(argv[1]) == "--contention") {
    return run_contention();
  }
  if (test_table6_boundary_rounding() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_reference_coordinates() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_bin_boundaries_and_extrema() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_fit_parity_stretch_native() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_format_converter_yuv_patch_pins() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_format_converter_chroma_patch() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_batch_table6_matches_oracle() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_reference_marker_hit_visible() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_reference_marker_outline_density_visible() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_reference_marker_outline_identifiable_when_saturated() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_forced_worker_roi_shrink() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_clipped_padded_oracle_parity() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_transfer_tag_does_not_change_bins() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_worker_parity() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_mixed_sdr_hdr() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_output_masks() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  std::cout << "test_hdr_vectorscope: OK\n";
  return EXIT_SUCCESS;
}