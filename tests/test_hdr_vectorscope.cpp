#include "format_converter.h"
#include "frame_metadata.h"
#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_luminance_waveform.h"
#include "hdr_metadata.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "hdr_vectorscope_color.h"
#include "row_workers.h"
#include "video_frame_buffer_pool.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
extern "C" {
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace {

using namespace hdr_vectorscope_color;

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

[[noreturn]] void exit_hung_submitters(const char* msg) {
  std::cerr << "FAIL: " << msg << "\n";
#if defined(_WIN32)
  TerminateProcess(GetCurrentProcess(), static_cast<UINT>(EXIT_FAILURE));
#endif
  std::_Exit(EXIT_FAILURE);
}

// Independent long-double duplicate of BT.2100 Table 6 (non-constant-luminance R′G′B′ → Cb/Cr).
constexpr long double kLdKr = 2627.0L / 10000.0L;
constexpr long double kLdKg = 6780.0L / 10000.0L;
constexpr long double kLdKb = 593.0L / 10000.0L;
constexpr long double kLdCbDivisor = 18814.0L / 10000.0L;
constexpr long double kLdCrDivisor = 14746.0L / 10000.0L;
constexpr long double kLdRgb48Scale = 1.0L / 65535.0L;

// BT.2111-2 published codes, written here so the oracle does not import production peak constants.
// HLG: Table 2 narrow-range 75% peak 721, black pedestal 64. PQ: Table 4 full-range ~58% peak 593, black 0.
constexpr int kOracleHlgPeak10 = 721;
constexpr int kOracleHlgBlack10 = 64;
constexpr int kOraclePqPeak10 = 593;
constexpr int kOraclePqBlack10 = 0;

uint16_t oracle_nr_code_to_rgb48(const int code_10) {
  if (code_10 <= kOracleHlgBlack10) {
    return 0;
  }
  const long double rp = (static_cast<long double>(code_10) - 64.0L) / 876.0L;
  return static_cast<uint16_t>(std::lround(std::min(1.0L, std::max(0.0L, rp)) * 65535.0L));
}

uint16_t oracle_fr_code_to_rgb48(const int code_10) {
  const long double rp = static_cast<long double>(code_10) / 1023.0L;
  return static_cast<uint16_t>(std::lround(std::min(1.0L, std::max(0.0L, rp)) * 65535.0L));
}

struct OracleCbCr {
  long double cb{0.0L};
  long double cr{0.0L};
};

OracleCbCr oracle_project_rgb48_ld(const uint16_t r, const uint16_t g, const uint16_t b) {
  const long double rp = static_cast<long double>(r) * kLdRgb48Scale;
  const long double gp = static_cast<long double>(g) * kLdRgb48Scale;
  const long double bp = static_cast<long double>(b) * kLdRgb48Scale;
  const long double y = kLdKr * rp + kLdKg * gp + kLdKb * bp;
  return {(bp - y) / kLdCbDivisor, (rp - y) / kLdCrDivisor};
}

int oracle_bin_index_ld(const long double signal) {
  const long double clamped = std::max(static_cast<long double>(kAxisMin), std::min(signal, static_cast<long double>(kAxisMax)));
  const long double idx_f = (clamped - static_cast<long double>(kAxisMin)) * static_cast<long double>(kInvAxisSpan) * static_cast<long double>(kMaxBinIndex);
  const int idx = static_cast<int>(std::lround(idx_f));
  return std::max(0, std::min(kMaxBinIndex, idx));
}

struct OracleBar {
  const char* name;
  uint16_t r;
  uint16_t g;
  uint16_t b;
  long double cb;
  long double cr;
  int cb_idx;
  int cr_idx;
};

OracleBar oracle_make_bar(const char* name, const uint16_t r, const uint16_t g, const uint16_t b) {
  const OracleCbCr xy = oracle_project_rgb48_ld(r, g, b);
  return {name, r, g, b, xy.cb, xy.cr, oracle_bin_index_ld(xy.cb), oracle_bin_index_ld(xy.cr)};
}

std::array<OracleBar, 7> oracle_bt2111_pq_bars() {
  const uint16_t peak = oracle_fr_code_to_rgb48(kOraclePqPeak10);
  return {{
      oracle_make_bar("gray", peak, peak, peak),
      oracle_make_bar("yellow", peak, peak, 0),
      oracle_make_bar("cyan", 0, peak, peak),
      oracle_make_bar("green", 0, peak, 0),
      oracle_make_bar("magenta", peak, 0, peak),
      oracle_make_bar("red", peak, 0, 0),
      oracle_make_bar("blue", 0, 0, peak),
  }};
}

std::array<OracleBar, 7> oracle_bt2111_hlg_bars() {
  const uint16_t peak = oracle_nr_code_to_rgb48(kOracleHlgPeak10);
  return {{
      oracle_make_bar("gray", peak, peak, peak),
      oracle_make_bar("yellow", peak, peak, 0),
      oracle_make_bar("cyan", 0, peak, peak),
      oracle_make_bar("green", 0, peak, 0),
      oracle_make_bar("magenta", peak, 0, peak),
      oracle_make_bar("red", peak, 0, 0),
      oracle_make_bar("blue", 0, 0, peak),
  }};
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

  void fill_rgb(const uint16_t r, const uint16_t g, const uint16_t b) {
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

uint16_t pq_sample(const float nits) {
  const float pq = hdr_color::linear_nits_to_pq_signal(nits);
  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, pq)) * 65535.0F));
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

void fill_encoded_scene(FrameHolder& frame, const int seed, const bool chroma_heavy) {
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
      if (chroma_heavy) {
        r *= 0.45F + 0.55F * std::sin(static_cast<float>(x + seed) * 0.17F);
        g *= 0.40F + 0.60F * std::cos(static_cast<float>(y + seed) * 0.11F);
        b *= 0.35F + 0.65F * std::sin(static_cast<float>(x - y + seed) * 0.09F);
      }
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

void fill_neutral_collision_scene(FrameHolder& frame, const int seed) {
  const auto& peak = reference_bars(ReferenceTransfer::Pq58)[0];
  for (int y = 0; y < frame.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    for (int x = 0; x < frame.frame->width; ++x) {
      const bool accent = ((x + y + seed) % 97) == 0;
      if (accent) {
        row[x * 3 + 0] = reference_bars(ReferenceTransfer::Pq58)[5].r;
        row[x * 3 + 1] = reference_bars(ReferenceTransfer::Pq58)[5].g;
        row[x * 3 + 2] = reference_bars(ReferenceTransfer::Pq58)[5].b;
      } else {
        row[x * 3 + 0] = peak.r;
        row[x * 3 + 1] = peak.g;
        row[x * 3 + 2] = peak.b;
      }
    }
  }
}

bool pane_bins_equal(const hdr_vectorscope::PaneVectorscope& a, const hdr_vectorscope::PaneVectorscope& b) {
  return a.bins == b.bins && a.valid_total == b.valid_total;
}

bool bins_sum_to_valid(const hdr_vectorscope::PaneVectorscope& pane) {
  uint64_t sum = 0;
  for (const uint64_t c : pane.bins) {
    sum += c;
  }
  return sum == pane.valid_total;
}

int oracle_bin_for_pixel(const AVFrame& frame, const uint16_t r, const uint16_t g, const uint16_t b, const float sdr_white_nits, const hdr_vectorscope::PaneMode mode) {
  if (mode == hdr_vectorscope::PaneMode::SdrToPq) {
    const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(r, g, b, frame.color_trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, frame.color_primaries);
    const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
    const OracleCbCr xy = oracle_project_rgb48_ld(pq[0], pq[1], pq[2]);
    return flat_bin_index(oracle_bin_index_ld(xy.cb), oracle_bin_index_ld(xy.cr));
  }
  const OracleCbCr xy = oracle_project_rgb48_ld(r, g, b);
  return flat_bin_index(oracle_bin_index_ld(xy.cb), oracle_bin_index_ld(xy.cr));
}

void oracle_accumulate_pane(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, hdr_vectorscope::PaneVectorscope& out,
                            const float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits) {
  out.clear_bins();
  std::string unavailable;
  std::string label;
  out.mode = hdr_vectorscope::classify_pane_mode(frame, unavailable, label);
  out.unavailable_reason = unavailable;
  out.pane_label = label;
  if (out.mode == hdr_vectorscope::PaneMode::Unavailable) {
    return;
  }
  const hdr_luminance_scope_row::SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  const uint8_t* base = frame.data[0];
  const int linesize = frame.linesize[0];
  for (int sy = bounds.y0; sy < bounds.y1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(base + static_cast<ptrdiff_t>(sy) * linesize);
    for (int x = bounds.x0; x < bounds.x1; ++x) {
      if (!hdr_luminance_waveform::is_sampleable_canvas_pixel(fit, frame.width, frame.height, content_w, content_h, x, sy)) {
        continue;
      }
      const uint16_t* pixel = row + x * 3;
      const int flat = oracle_bin_for_pixel(frame, pixel[0], pixel[1], pixel[2], sdr_white_nits, out.mode);
      ++out.bins[static_cast<size_t>(flat)];
      ++out.valid_total;
    }
  }
}

bool dispatch_slots_are(const int active) {
  const auto& slots = hdr_vectorscope::last_vectorscope_dispatch_slots();
  for (int i = 0; i < 4; ++i) {
    if (slots[static_cast<size_t>(i)] != (i < active ? 1 : 0)) {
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

AVFrame* make_pooled_rgb48(VideoFrameBufferPool& pool, const int w, const int h, const AVColorTransferCharacteristic trc, const AVColorPrimaries primaries) {
  AVFrame* frame = av_frame_alloc();
  frame->width = w;
  frame->height = h;
  frame->format = AV_PIX_FMT_RGB48LE;
  pool.allocate(frame, w, h, AV_PIX_FMT_RGB48LE);
  frame->color_trc = trc;
  frame->color_primaries = primaries;
  frame->color_range = AVCOL_RANGE_JPEG;
  return frame;
}

void fill_avframe_pattern(AVFrame* frame, const int seed) {
  for (int y = 0; y < frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);
    for (int x = 0; x < frame->width; ++x) {
      const float nits = 5.0F + static_cast<float>((x * 7 + y * 11 + seed) % 950);
      const uint16_t s = pq_sample(nits);
      row[x * 3 + 0] = s;
      row[x * 3 + 1] = s;
      row[x * 3 + 2] = s;
    }
  }
}

int pane_plot_size(const int pane_width, const int pane_height) {
  const int margin = hdr_luminance_waveform::kDefaultAxisLabelMargin;
  const int usable_w = std::max(1, pane_width - margin - 4);
  const int usable_h = std::max(1, pane_height - hdr_luminance_waveform::kPlotBottomLegend - hdr_luminance_waveform::kPlotTopMargin);
  return std::max(1, std::min(usable_w, usable_h));
}

int pane_plot_x(const int pane_width, const int plot_size) {
  const int margin = hdr_luminance_waveform::kDefaultAxisLabelMargin;
  const int usable_w = std::max(1, pane_width - margin - 4);
  return margin + (usable_w - plot_size) / 2;
}

int pane_plot_y(const int pane_height, const int plot_size) {
  const int usable_h = std::max(1, pane_height - hdr_luminance_waveform::kPlotBottomLegend - hdr_luminance_waveform::kPlotTopMargin);
  return hdr_luminance_waveform::kPlotTopMargin + (usable_h - plot_size) / 2;
}

// Drawable position from the acceptance contract, not from the production plot helpers.
// Cb increases right; Cr increases up, so only the drawn Y is inverted.
int contract_plot_x(const int cb_idx, const int plot_x, const int plot_size) {
  return plot_x + static_cast<int>(std::lround((static_cast<long double>(cb_idx) / 256.0L) * static_cast<long double>(plot_size - 1)));
}

int contract_plot_y(const int cr_idx, const int plot_y, const int plot_size) {
  return plot_y + plot_size - 1 - static_cast<int>(std::lround((static_cast<long double>(cr_idx) / 256.0L) * static_cast<long double>(plot_size - 1)));
}

uint8_t expected_density_brightness(const uint64_t count, const uint64_t peak) {
  if (count == 0 || peak == 0) {
    return 0;
  }
  const float normalized = std::log1p(static_cast<float>(count)) / std::log1p(static_cast<float>(peak));
  return static_cast<uint8_t>(std::lround(std::min(1.0F, normalized) * 255.0F));
}

void rgb_pixel_at(const std::vector<uint8_t>& rgb, const int width, const int x, const int y, uint8_t& r, uint8_t& g, uint8_t& b) {
  const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3;
  r = rgb[i + 0];
  g = rgb[i + 1];
  b = rgb[i + 2];
}

ReferenceBar wrong_bar_rgb48(const char* name, const uint16_t r, const uint16_t g, const uint16_t b) {
  const uint16_t zero = static_cast<uint16_t>(std::lround(64.0 * 65535.0 / 1023.0));
  const uint16_t rr = (r == 0) ? zero : r;
  const uint16_t gg = (g == 0) ? zero : g;
  const uint16_t bb = (b == 0) ? zero : b;
  const Bt2020CbCr xy = project_rgb48_signal(rr, gg, bb);
  int cb_idx = 0;
  int cr_idx = 0;
  project_rgb48_to_bin_indices(rr, gg, bb, cb_idx, cr_idx);
  return {name, rr, gg, bb, xy.cb, xy.cr, cb_idx, cr_idx};
}

std::array<ReferenceBar, 7> wrong_reference_bars(const ReferenceTransfer transfer) {
  const auto& ok = reference_bars(transfer);
  std::array<ReferenceBar, 7> out;
  for (size_t i = 0; i < out.size(); ++i) {
    if (std::strcmp(ok[i].name, "gray") == 0) {
      out[i] = ok[i];
    } else {
      out[i] = wrong_bar_rgb48(ok[i].name, ok[i].r, ok[i].g, ok[i].b);
    }
  }
  return out;
}

int test_bt2111_oracle_bars() {
  constexpr int kPaneW = 512;
  constexpr int kPaneH = 512;
  const int plot_size = pane_plot_size(kPaneW, kPaneH);
  const int plot_x = pane_plot_x(kPaneW, plot_size);
  const int plot_y = pane_plot_y(kPaneH, plot_size);

  const struct TransferCase {
    ReferenceTransfer transfer;
    std::array<OracleBar, 7> oracle;
  } cases[] = {{ReferenceTransfer::Pq58, oracle_bt2111_pq_bars()}, {ReferenceTransfer::Hlg75, oracle_bt2111_hlg_bars()}};

  for (const auto& c : cases) {
    const auto& oracle = c.oracle;
    const auto& prod = reference_bars(c.transfer);
    hdr_vectorscope::VectorscopeData mark_data;
    mark_data.left.mode = c.transfer == ReferenceTransfer::Pq58 ? hdr_vectorscope::PaneMode::NativePq : hdr_vectorscope::PaneMode::NativeHlg;
    mark_data.left.bins.assign(hdr_vectorscope::kDensityBinCount, 0);
    mark_data.shared_peak_count = 1;
    std::vector<uint8_t> rgb;
    hdr_luminance_waveform::HstackLayout layout;
    std::string title;
    if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(mark_data, kPaneW, kPaneH, rgb, layout, title)) {
      return fail("bitmap build for bar marks");
    }
    for (size_t i = 0; i < oracle.size(); ++i) {
      const OracleBar& ob = oracle[i];
      const ReferenceBar& bar = prod[i];
      if (bar.r != ob.r || bar.g != ob.g || bar.b != ob.b) {
        return fail(std::string("production RGB48 mismatch for ") + ob.name);
      }
      int prod_cb = 0;
      int prod_cr = 0;
      project_rgb48_to_bin_indices(bar.r, bar.g, bar.b, prod_cb, prod_cr);
      if (prod_cb != ob.cb_idx || prod_cr != ob.cr_idx) {
        return fail(std::string("production bin mismatch for ") + ob.name);
      }
      if (bar.cb_idx != ob.cb_idx || bar.cr_idx != ob.cr_idx) {
        return fail(std::string("reference table bin mismatch for ") + ob.name);
      }
      if (std::fabs(static_cast<long double>(bar.cb) - ob.cb) > 1e-9L || std::fabs(static_cast<long double>(bar.cr) - ob.cr) > 1e-9L) {
        return fail(std::string("signed Cb/Cr mismatch for ") + ob.name);
      }
      if (std::strcmp(ob.name, "gray") == 0 && (std::fabs(ob.cb) > 1e-9L || std::fabs(ob.cr) > 1e-9L || ob.cb_idx != kNeutralIndex || ob.cr_idx != kNeutralIndex)) {
        return fail("neutral bar must be signed zero at the center bin");
      }
      const int px = contract_plot_x(ob.cb_idx, plot_x, plot_size);
      const int py = contract_plot_y(ob.cr_idx, plot_y, plot_size);
      if (px < plot_x || py < plot_y || px >= plot_x + plot_size || py >= plot_y + plot_size) {
        return fail(std::string("plot position out of bounds for ") + ob.name);
      }
      uint8_t pr = 0;
      uint8_t pg = 0;
      uint8_t pb = 0;
      rgb_pixel_at(rgb, layout.out_width, px, py, pr, pg, pb);
      if (std::strcmp(ob.name, "gray") == 0) {
        if (pb < 180 || pg < 100 || pr > 120) {
          return fail("neutral mark missing at the contract center");
        }
      } else if (pg < 180 || pr < 140 || pb > 160) {
        return fail(std::string("rendered bar mark missing at contract position for ") + ob.name);
      }
    }
  }
  return EXIT_SUCCESS;
}

int test_half_bin_oracle_pixels() {
  const struct PixelCase {
    uint16_t r;
    uint16_t g;
    uint16_t b;
    int expect_cb;
    int expect_cr;
  } cases[] = {{61313, 11030, 27376, 132, 224}, {27599, 13696, 11498, 116, 155}, {63314, 65330, 0, 2, 134}, {0, 65526, 62455, 158, 1}};
  for (const auto& c : cases) {
    const OracleCbCr xy = oracle_project_rgb48_ld(c.r, c.g, c.b);
    const int cb_idx = oracle_bin_index_ld(xy.cb);
    const int cr_idx = oracle_bin_index_ld(xy.cr);
    if (cb_idx != c.expect_cb || cr_idx != c.expect_cr) {
      return fail("half-bin oracle mismatch");
    }
    int prod_cb = 0;
    int prod_cr = 0;
    project_rgb48_to_bin_indices(c.r, c.g, c.b, prod_cb, prod_cr);
    if (prod_cb != cb_idx || prod_cr != cr_idx) {
      return fail("production must match long-double oracle at half-bin boundary");
    }
    FrameHolder frame(4, 4, AVCOL_TRC_SMPTE2084);
    frame.fill_rgb(c.r, c.g, c.b);
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(4, 4, 0, 0, 4, 4);
    hdr_vectorscope::PaneVectorscope serial;
    hdr_vectorscope::PaneVectorscope parallel;
    hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, 4, 4, serial);
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 4, 4, parallel, 4);
    const int flat = flat_bin_index(cb_idx, cr_idx);
    if (serial.bins[static_cast<size_t>(flat)] != serial.valid_total || !pane_bins_equal(serial, parallel)) {
      return fail("half-bin pixel must accumulate in oracle bin");
    }
  }
  return EXIT_SUCCESS;
}

int test_wrong_reference_bars_differ() {
  for (const ReferenceTransfer transfer : {ReferenceTransfer::Pq58, ReferenceTransfer::Hlg75}) {
    const auto wrong = wrong_reference_bars(transfer);
    const auto& ok = reference_bars(transfer);
    bool any_differ = false;
    for (size_t i = 0; i < ok.size(); ++i) {
      if (std::strcmp(ok[i].name, "gray") == 0) {
        continue;
      }
      FrameHolder ok_frame(2, 2, AVCOL_TRC_SMPTE2084);
      FrameHolder wrong_frame(2, 2, AVCOL_TRC_SMPTE2084);
      ok_frame.fill_rgb(ok[i].r, ok[i].g, ok[i].b);
      wrong_frame.fill_rgb(wrong[i].r, wrong[i].g, wrong[i].b);
      const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(2, 2, 0, 0, 2, 2);
      hdr_vectorscope::PaneVectorscope ok_pane;
      hdr_vectorscope::PaneVectorscope wrong_pane;
      hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*ok_frame.frame, horizon, ConversionFit::Stretch, 2, 2, ok_pane);
      hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*wrong_frame.frame, horizon, ConversionFit::Stretch, 2, 2, wrong_pane);
      if (ok[i].cb_idx == wrong[i].cb_idx && ok[i].cr_idx == wrong[i].cr_idx) {
        return fail(std::string("wrong bar must use a different bin for ") + ok[i].name);
      }
      if (pane_bins_equal(ok_pane, wrong_pane)) {
        return fail(std::string("wrong chroma-zero bars must not match corrected bins for ") + ok[i].name);
      }
      any_differ = true;
    }
    if (!any_differ) {
      return fail("expected at least one chromatic wrong bar");
    }
  }
  return EXIT_SUCCESS;
}

int test_boundary_counterexample() {
  constexpr uint16_t kR = 49217;
  constexpr uint16_t kG = 26990;
  constexpr uint16_t kB = 20069;
  const OracleCbCr xy = oracle_project_rgb48_ld(kR, kG, kB);
  const int cb_idx = oracle_bin_index_ld(xy.cb);
  const int cr_idx = oracle_bin_index_ld(xy.cr);
  if (cr_idx != 172) {
    return fail("boundary counterexample Cr bin must be 172");
  }
  (void)cb_idx;

  FrameHolder frame(8, 8, AVCOL_TRC_SMPTE2084);
  frame.fill_rgb(kR, kG, kB);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(8, 8, 0, 0, 8, 8);
  hdr_vectorscope::PaneVectorscope baseline;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, 8, 8, baseline);
  const int flat = flat_bin_index(cb_idx, cr_idx);
  if (baseline.bins[static_cast<size_t>(flat)] != baseline.valid_total) {
    return fail("boundary pixel must land in the oracle bin");
  }
  for (const int workers : {1, 2, 3, 4}) {
    hdr_vectorscope::PaneVectorscope parallel;
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 8, 8, parallel, workers);
    if (!pane_bins_equal(baseline, parallel) || !bins_sum_to_valid(parallel)) {
      return fail("boundary counterexample must match across workers=" + std::to_string(workers));
    }
  }
  return EXIT_SUCCESS;
}

int test_worker_identity() {
  FrameHolder odd(127, 129, AVCOL_TRC_SMPTE2084);
  const auto& yellow = reference_bars(ReferenceTransfer::Pq58)[1];
  odd.fill_rgb(yellow.r, yellow.g, yellow.b);
  const auto odd_horizon = hdr_luminance_waveform::shared_waveform_horizon(127, 129, 2, 3, 120, 121);
  hdr_vectorscope::PaneVectorscope odd_baseline;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*odd.frame, odd_horizon, ConversionFit::Stretch, 127, 129, odd_baseline);
  for (const int workers : {1, 2, 3, 4}) {
    hdr_vectorscope::PaneVectorscope odd_parallel;
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*odd.frame, odd_horizon, ConversionFit::Stretch, 127, 129, odd_parallel, workers);
    if (!pane_bins_equal(odd_baseline, odd_parallel) || !bins_sum_to_valid(odd_parallel)) {
      return fail("odd clipped ROI must match serial for workers=" + std::to_string(workers));
    }
    if (!dispatch_slots_are(expected_active_slots(121, workers))) {
      return fail("dispatch slots must follow worker request on odd ROI");
    }
  }

  FrameHolder native(32, 32, AVCOL_TRC_SMPTE2084);
  native.fill_rgb(reference_bars(ReferenceTransfer::Pq58)[0].r, reference_bars(ReferenceTransfer::Pq58)[0].g, reference_bars(ReferenceTransfer::Pq58)[0].b);
  uint16_t* pad = reinterpret_cast<uint16_t*>(native.frame->data[0]);
  const auto& red = reference_bars(ReferenceTransfer::Pq58)[5];
  pad[0] = red.r;
  pad[1] = red.g;
  pad[2] = red.b;
  const auto native_horizon = hdr_luminance_waveform::shared_waveform_horizon(32, 32, 0, 0, 32, 32);
  hdr_vectorscope::PaneVectorscope native_serial;
  hdr_vectorscope::PaneVectorscope native_parallel;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*native.frame, native_horizon, ConversionFit::Native, 8, 8, native_serial);
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*native.frame, native_horizon, ConversionFit::Native, 8, 8, native_parallel, 4);
  const int red_bin = flat_bin_index(red.cb_idx, red.cr_idx);
  if (native_serial.valid_total != 64 || native_parallel.valid_total != 64 || native_serial.bins[static_cast<size_t>(red_bin)] != 0 || native_parallel.bins[static_cast<size_t>(red_bin)] != 0 ||
      !pane_bins_equal(native_serial, native_parallel)) {
    return fail("native-fit content must exclude padded bright corner");
  }

  FrameHolder padded(32, 32, AVCOL_TRC_SMPTE2084);
  fill_pattern(padded, 1);
  const auto padding_only = hdr_luminance_waveform::shared_waveform_horizon(32, 32, 40, 40, 8, 8);
  hdr_vectorscope::PaneVectorscope padding_pane;
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*padded.frame, padding_only, ConversionFit::Stretch, 32, 32, padding_pane, 4);
  if (padding_pane.valid_total != 0) {
    return fail("padding-only ROI must return zero valid samples");
  }

  FrameHolder long_frame(8, 5, AVCOL_TRC_SMPTE2084);
  FrameHolder short_frame(8, 3, AVCOL_TRC_SMPTE2084);
  fill_pattern(long_frame, 3);
  fill_pattern(short_frame, 99);
  const auto long_horizon = hdr_luminance_waveform::shared_waveform_horizon(8, 5, 0, 0, 8, 5);
  const auto short_horizon = hdr_luminance_waveform::shared_waveform_horizon(8, 3, 0, 0, 8, 3);
  hdr_vectorscope::PaneVectorscope first;
  hdr_vectorscope::PaneVectorscope second;
  hdr_vectorscope::PaneVectorscope serial_second;
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*long_frame.frame, long_horizon, ConversionFit::Stretch, 8, 5, first, 4);
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*short_frame.frame, short_horizon, ConversionFit::Stretch, 8, 3, second, 4);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*short_frame.frame, short_horizon, ConversionFit::Stretch, 8, 3, serial_second);
  if (!pane_bins_equal(second, serial_second) || !bins_sum_to_valid(second)) {
    return fail("repeat jobs must not leak partial counts from a taller frame");
  }
  (void)first;
  return EXIT_SUCCESS;
}

int test_presentation_density_max() {
  constexpr int kPaneW = 1024;
  constexpr int kPaneH = 256;
  constexpr int kDenseCb = 140;
  constexpr int kSparseCb = 141;
  const auto& red = reference_bars(ReferenceTransfer::Pq58)[5];
  const int cr_row = red.cr_idx;

  hdr_vectorscope::VectorscopeData data;
  data.left.mode = hdr_vectorscope::PaneMode::NativePq;
  data.left.bins.assign(hdr_vectorscope::kDensityBinCount, 0);
  data.left.valid_total = 101;
  data.left.bins[static_cast<size_t>(flat_bin_index(kDenseCb, cr_row))] = 100;
  data.left.bins[static_cast<size_t>(flat_bin_index(kSparseCb, cr_row))] = 1;
  data.shared_peak_count = 100;

  const int plot_size = pane_plot_size(kPaneW, kPaneH);
  const int plot_x = pane_plot_x(kPaneW, plot_size);
  const int plot_y = pane_plot_y(kPaneH, plot_size);
  const int px_dense = plot_x_for_cb_index(kDenseCb, plot_x, plot_size);
  const int px_sparse = plot_x_for_cb_index(kSparseCb, plot_x, plot_size);
  const int py = plot_y_for_cr_index(cr_row, plot_y, plot_size);
  if (px_dense != px_sparse) {
    return fail("presentation density fixture must map both bins to one drawable pixel");
  }

  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::string title;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(data, kPaneW, kPaneH, rgb, layout, title)) {
    return fail("density bitmap build");
  }

  const uint8_t expect_v = expected_density_brightness(100, 100);
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  rgb_pixel_at(rgb, layout.out_width, px_dense, py, r, g, b);
  if (r < expect_v || g < expect_v) {
    return fail("collision pixel must use the brighter dense bin count");
  }

  const int red_px = plot_x_for_cb_index(red.cb_idx, plot_x, plot_size);
  const int red_py = plot_y_for_cr_index(red.cr_idx, plot_y, plot_size);
  rgb_pixel_at(rgb, layout.out_width, red_px, red_py, r, g, b);
  if (r < 160 || g < 200) {
    return fail("red reference target mark must remain visible over the trace");
  }
  return EXIT_SUCCESS;
}

int test_unavailable_labels() {
  FrameHolder bad(8, 8, AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT709);
  bad.fill_rgb(10000, 10000, 10000);
  FrameHolder good(8, 8, AVCOL_TRC_SMPTE2084);
  good.fill_rgb(10000, 10000, 10000);
  hdr_vectorscope::VectorscopeData data;
  hdr_vectorscope::compute_vectorscope_data(*bad.frame, *good.frame, ConversionFit::Stretch, 8, 8, 8, 8, 0, 0, 8, 8, data);
  if (data.left.mode != hdr_vectorscope::PaneMode::Unavailable || data.left.unavailable_reason != "PQ/HLG requires BT.2020 primaries") {
    return fail("PQ with BT.709 primaries must be unavailable");
  }
  const std::string title = hdr_vectorscope::build_window_title_suffix(data);
  if (title.find("unavailable: PQ/HLG requires BT.2020 primaries") == std::string::npos) {
    return fail("unavailable_reason must appear in the title suffix");
  }

  FrameHolder srgb(4, 4, AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709);
  FrameHolder bt709(4, 4, AVCOL_TRC_BT709, AVCOL_PRI_BT709);
  srgb.fill_rgb(32000, 12000, 8000);
  bt709.fill_rgb(32000, 12000, 8000);
  hdr_vectorscope::VectorscopeData sdr_data;
  hdr_vectorscope::compute_vectorscope_data(*srgb.frame, *bt709.frame, ConversionFit::Stretch, 4, 4, 4, 4, 0, 0, 4, 4, sdr_data);
  if (sdr_data.left.pane_label.find("sRGB") == std::string::npos || sdr_data.right.pane_label.find("BT.709") == std::string::npos) {
    return fail("SDR pane labels must distinguish sRGB from BT.709 transfer");
  }
  if (sdr_data.left.pane_label == sdr_data.right.pane_label) {
    return fail("identical RGB48 must still show distinct transfer labels");
  }

  FrameHolder gamma28(4, 4, AVCOL_TRC_GAMMA28, AVCOL_PRI_BT470BG);
  FrameHolder pq(4, 4, AVCOL_TRC_SMPTE2084);
  gamma28.fill_rgb(20000, 8000, 12000);
  pq.fill_rgb(20000, 8000, 12000);
  hdr_vectorscope::VectorscopeData g28_data;
  hdr_vectorscope::compute_vectorscope_data(*gamma28.frame, *pq.frame, ConversionFit::Stretch, 4, 4, 4, 4, 0, 0, 4, 4, g28_data);
  if (g28_data.left.pane_label.find("gamma 2.8") == std::string::npos) {
    return fail("gamma 2.8 SDR pane must label the actual transfer");
  }
  return EXIT_SUCCESS;
}

int test_complete_grid_oracle() {
  FrameHolder varied(160, 37, AVCOL_TRC_SMPTE2084);
  fill_encoded_scene(varied, 7, true);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(160, 37, 1, 2, 159, 33);
  hdr_vectorscope::PaneVectorscope oracle;
  oracle_accumulate_pane(*varied.frame, horizon, ConversionFit::Stretch, 31, 37, oracle);
  if (oracle.valid_total == 0 || !bins_sum_to_valid(oracle)) {
    return fail("oracle grid must have nonzero valid_total");
  }
  for (const int workers : {1, 2, 3, 4}) {
    hdr_vectorscope::PaneVectorscope parallel;
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*varied.frame, horizon, ConversionFit::Stretch, 160, 37, parallel, workers);
    if (!pane_bins_equal(oracle, parallel) || !bins_sum_to_valid(parallel)) {
      return fail("complete grid must match independent oracle for workers=" + std::to_string(workers));
    }
  }
  FrameHolder collision(16, 16, AVCOL_TRC_SMPTE2084);
  fill_neutral_collision_scene(collision, 4);
  const auto collision_horizon = hdr_luminance_waveform::shared_waveform_horizon(16, 16, 0, 0, 16, 16);
  hdr_vectorscope::PaneVectorscope collision_oracle;
  oracle_accumulate_pane(*collision.frame, collision_horizon, ConversionFit::Stretch, 16, 16, collision_oracle);
  hdr_vectorscope::PaneVectorscope collision_parallel;
  hdr_vectorscope::accumulate_pane_vectorscope_optimized(*collision.frame, collision_horizon, ConversionFit::Stretch, 16, 16, collision_parallel);
  if (!pane_bins_equal(collision_oracle, collision_parallel)) {
    return fail("neutral-collision grid must match oracle");
  }
  return EXIT_SUCCESS;
}

AVFrame* convert_yuv_strip(const int w, const int h, AVPixelFormat yuv_fmt, AVColorRange yuv_range, AVColorPrimaries primaries, AVColorTransferCharacteristic trc, AVColorSpace colorspace,
                           const std::function<void(AVFrame&)>& fill_yuv) {
  AVFrame* yuv = av_frame_alloc();
  AVFrame* rgb48 = av_frame_alloc();
  if (yuv == nullptr || rgb48 == nullptr) {
    return nullptr;
  }
  yuv->width = rgb48->width = w;
  yuv->height = rgb48->height = h;
  yuv->format = yuv_fmt;
  rgb48->format = AV_PIX_FMT_RGB48LE;
  yuv->color_primaries = primaries;
  yuv->color_trc = trc;
  yuv->colorspace = colorspace;
  yuv->color_range = yuv_range;
  if (av_frame_get_buffer(yuv, 32) < 0 || av_frame_get_buffer(rgb48, 32) < 0) {
    av_frame_free(&yuv);
    av_frame_free(&rgb48);
    return nullptr;
  }
  fill_yuv(*yuv);
  hdr_metadata::validate_hdr_filtered_frame("vectorscope converter", *yuv);
  FormatConverter converter(w, h, w, h, yuv_fmt, AV_PIX_FMT_RGB48LE, colorspace, yuv_range, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
  converter(yuv, rgb48);
  rgb48->color_trc = trc;
  rgb48->color_primaries = primaries;
  rgb48->color_range = AVCOL_RANGE_JPEG;
  hdr_metadata::validate_hdr_converted_frame("vectorscope converter", *rgb48);
  av_frame_free(&yuv);
  return rgb48;
}

int test_converter_hdr_native_bins() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  constexpr int kW = 16;
  constexpr int kH = 8;
  const auto fill_pq_y = [](AVFrame& yuv, const uint16_t y_luma, const uint16_t cb, const uint16_t cr) {
    for (int y = 0; y < yuv.height; ++y) {
      auto* row = reinterpret_cast<uint16_t*>(yuv.data[0] + y * yuv.linesize[0]);
      for (int x = 0; x < yuv.width; ++x) {
        row[x] = y_luma;
      }
    }
    for (int plane = 1; plane <= 2; ++plane) {
      const uint16_t chroma = plane == 1 ? cb : cr;
      for (int py = 0; py < yuv.height / 2; ++py) {
        uint16_t* row = reinterpret_cast<uint16_t*>(yuv.data[plane] + py * yuv.linesize[plane]);
        for (int px = 0; px < yuv.width / 2; ++px) {
          row[px] = chroma;
        }
      }
    }
  };

  struct StripCase {
    const char* label;
    AVColorRange range;
    uint16_t y_code;
    uint16_t cb;
    uint16_t cr;
    int patch_x;
  };
  const StripCase strips[] = {
      {"nr_black", AVCOL_RANGE_MPEG, 64, 512, 512, 2},
      {"nr_peak", AVCOL_RANGE_MPEG, 940, 512, 512, 10},
      {"nr_clip", AVCOL_RANGE_MPEG, 1023, 64, 960, 14},
      {"fr_black", AVCOL_RANGE_JPEG, 0, 512, 512, 2},
      {"fr_legal_not_peak", AVCOL_RANGE_JPEG, 940, 512, 512, 6},
      {"fr_peak", AVCOL_RANGE_JPEG, 1023, 512, 512, 10},
  };

  for (const auto& strip : strips) {
    AVFrame* rgb48 = convert_yuv_strip(kW, kH, AV_PIX_FMT_YUV420P10LE, strip.range, AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084, AVCOL_SPC_BT2020_NCL,
                                       [&](AVFrame& yuv) { fill_pq_y(yuv, strip.y_code, strip.cb, strip.cr); });
    if (rgb48 == nullptr) {
      return fail(std::string("HDR converter allocation for ") + strip.label);
    }
    const uint16_t* row = reinterpret_cast<const uint16_t*>(rgb48->data[0] + rgb48->linesize[0]);
    const uint16_t* px = row + strip.patch_x * 3;
    const int max_ch = std::max(px[0], std::max(px[1], px[2]));
    const int min_ch = std::min(px[0], std::min(px[1], px[2]));
    if (std::strcmp(strip.label, "nr_black") == 0 || std::strcmp(strip.label, "fr_black") == 0) {
      if (max_ch > 8) {
        av_frame_free(&rgb48);
        return fail(std::string("black code must stay near RGB48 zero, not a second range expansion, for ") + strip.label);
      }
    } else if (std::strcmp(strip.label, "nr_peak") == 0 || std::strcmp(strip.label, "fr_peak") == 0) {
      if (min_ch < 65000) {
        av_frame_free(&rgb48);
        return fail(std::string("published peak must reach full-range white for ") + strip.label);
      }
    } else if (std::strcmp(strip.label, "fr_legal_not_peak") == 0) {
      if (max_ch > 63000 || min_ch < 56000) {
        av_frame_free(&rgb48);
        return fail("full-range 940 is not code 1023 and must not be expanded as narrow-range peak");
      }
    } else if (std::strcmp(strip.label, "nr_clip") == 0) {
      if (max_ch == 0 || max_ch > 65535) {
        av_frame_free(&rgb48);
        return fail("clipped narrow-range chroma must remain in-range RGB48 and not collapse to black");
      }
    }
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kW, kH, strip.patch_x, 0, 1, kH);
    hdr_vectorscope::PaneVectorscope prod;
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(*rgb48, horizon, ConversionFit::Stretch, kW, kH, prod);
    hdr_vectorscope::PaneVectorscope oracle_pane;
    oracle_accumulate_pane(*rgb48, horizon, ConversionFit::Stretch, kW, kH, oracle_pane);
    if (!pane_bins_equal(prod, oracle_pane) || prod.valid_total != static_cast<uint64_t>(kH)) {
      av_frame_free(&rgb48);
      return fail(std::string("converter HDR bins must match oracle for ") + strip.label);
    }
    int expect_cb = 0;
    int expect_cr = 0;
    project_rgb48_to_bin_indices(px[0], px[1], px[2], expect_cb, expect_cr);
    if (prod.bins[static_cast<size_t>(flat_bin_index(expect_cb, expect_cr))] != static_cast<uint64_t>(kH)) {
      av_frame_free(&rgb48);
      return fail(std::string("converter center column bin mismatch for ") + strip.label);
    }
    if (std::strcmp(strip.label, "nr_black") == 0 || std::strcmp(strip.label, "fr_black") == 0 || std::strcmp(strip.label, "nr_peak") == 0 || std::strcmp(strip.label, "fr_peak") == 0 ||
        std::strcmp(strip.label, "fr_legal_not_peak") == 0) {
      if (expect_cb != kNeutralIndex || expect_cr != kNeutralIndex) {
        av_frame_free(&rgb48);
        return fail(std::string("neutral chroma must land on the center bin for ") + strip.label);
      }
    }
    av_frame_free(&rgb48);
  }

  AVFrame* hlg = convert_yuv_strip(kW, kH, AV_PIX_FMT_YUV420P10LE, AVCOL_RANGE_MPEG, AVCOL_PRI_BT2020, AVCOL_TRC_ARIB_STD_B67, AVCOL_SPC_BT2020_NCL,
                                  [&](AVFrame& yuv) { fill_pq_y(yuv, 940, 512, 512); });
  if (hlg == nullptr) {
    return fail("HLG converter allocation");
  }
  const uint16_t* hlg_px = reinterpret_cast<const uint16_t*>(hlg->data[0] + hlg->linesize[0]) + 10 * 3;
  if (std::min(hlg_px[0], std::min(hlg_px[1], hlg_px[2])) < 65000) {
    av_frame_free(&hlg);
    return fail("HLG narrow-range 940 must reach the same full-range white as PQ");
  }
  const auto hlg_horizon = hdr_luminance_waveform::shared_waveform_horizon(kW, kH, 10, 0, 1, kH);
  hdr_vectorscope::PaneVectorscope hlg_pane;
  hdr_vectorscope::accumulate_pane_vectorscope_optimized(*hlg, hlg_horizon, ConversionFit::Stretch, kW, kH, hlg_pane);
  if (hlg_pane.mode != hdr_vectorscope::PaneMode::NativeHlg || hlg_pane.bins[static_cast<size_t>(flat_bin_index(kNeutralIndex, kNeutralIndex))] != static_cast<uint64_t>(kH)) {
    av_frame_free(&hlg);
    return fail("HLG neutral peak must use the native signal path and the center bin");
  }
  av_frame_free(&hlg);
  return EXIT_SUCCESS;
}

int test_sdr_primaries_expected_bins() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  constexpr int kW = 8;
  constexpr int kH = 4;
  struct SdrCase {
    const char* label;
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
    AVColorSpace colorspace;
    uint16_t y_code;
    uint16_t cb;
    uint16_t cr;
  };
  const SdrCase cases[] = {
      {"bt709", AVCOL_TRC_BT709, AVCOL_PRI_BT709, AVCOL_SPC_BT709, 502, 384, 640},
      {"smpte170m", AVCOL_TRC_SMPTE170M, AVCOL_PRI_SMPTE170M, AVCOL_SPC_SMPTE170M, 470, 400, 620},
      {"bt601_pal", AVCOL_TRC_GAMMA28, AVCOL_PRI_BT470BG, AVCOL_SPC_BT470BG, 450, 420, 600},
      {"srgb", AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709, AVCOL_SPC_BT709, 520, 360, 650},
  };
  FrameHolder pq_ref(kW, kH, AVCOL_TRC_SMPTE2084);
  pq_ref.fill_rgb(reference_bars(ReferenceTransfer::Pq58)[0].r, reference_bars(ReferenceTransfer::Pq58)[0].g, reference_bars(ReferenceTransfer::Pq58)[0].b);

  for (const auto& c : cases) {
    AVFrame* rgb48 = convert_yuv_strip(kW, kH, AV_PIX_FMT_YUV420P10LE, AVCOL_RANGE_MPEG, c.primaries, c.trc, c.colorspace,
                                       [&](AVFrame& yuv) {
                                         for (int y = 0; y < yuv.height; ++y) {
                                           auto* row = reinterpret_cast<uint16_t*>(yuv.data[0] + y * yuv.linesize[0]);
                                           for (int x = 0; x < yuv.width; ++x) {
                                             row[x] = c.y_code;
                                           }
                                         }
                                         for (int plane = 1; plane <= 2; ++plane) {
                                           const uint16_t chroma = plane == 1 ? c.cb : c.cr;
                                           for (int py = 0; py < yuv.height / 2; ++py) {
                                             uint16_t* row = reinterpret_cast<uint16_t*>(yuv.data[plane] + py * yuv.linesize[plane]);
                                             for (int px = 0; px < yuv.width / 2; ++px) {
                                               row[px] = chroma;
                                             }
                                           }
                                         }
                                       });
    if (rgb48 == nullptr) {
      return fail(std::string("SDR converter allocation for ") + c.label);
    }
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kW, kH, 0, 0, kW, kH);
    hdr_vectorscope::PaneVectorscope sdr_prod;
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(*rgb48, horizon, ConversionFit::Stretch, kW, kH, sdr_prod);
    hdr_vectorscope::PaneVectorscope sdr_oracle;
    oracle_accumulate_pane(*rgb48, horizon, ConversionFit::Stretch, kW, kH, sdr_oracle);
    if (sdr_prod.mode != hdr_vectorscope::PaneMode::SdrToPq || !pane_bins_equal(sdr_prod, sdr_oracle)) {
      av_frame_free(&rgb48);
      return fail(std::string("SDR expected bins mismatch for ") + c.label);
    }
    hdr_vectorscope::PaneVectorscope naive;
    rgb48->color_trc = AVCOL_TRC_SMPTE2084;
    rgb48->color_primaries = AVCOL_PRI_BT2020;
    hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*rgb48, horizon, ConversionFit::Stretch, kW, kH, naive);
    rgb48->color_trc = c.trc;
    rgb48->color_primaries = c.primaries;
    if (naive.mode != hdr_vectorscope::PaneMode::NativePq || pane_bins_equal(sdr_prod, naive)) {
      av_frame_free(&rgb48);
      return fail(std::string("SDR converted bins must differ from direct BT.2020 projection of the same codes for ") + c.label);
    }
    hdr_vectorscope::VectorscopeData mixed;
    hdr_vectorscope::compute_vectorscope_data(*pq_ref.frame, *rgb48, ConversionFit::Stretch, kW, kH, kW, kH, 0, 0, kW, kH, mixed, hdr_color::kDefaultSdrWhiteNits);
    if (mixed.left.mode != hdr_vectorscope::PaneMode::NativePq || mixed.right.mode != hdr_vectorscope::PaneMode::SdrToPq) {
      av_frame_free(&rgb48);
      return fail(std::string("mixed PQ/SDR classification failed for ") + c.label);
    }
    if (!pane_bins_equal(mixed.right, sdr_oracle) || mixed.left.bins[static_cast<size_t>(flat_bin_index(kNeutralIndex, kNeutralIndex))] == 0) {
      av_frame_free(&rgb48);
      return fail(std::string("mixed pane bins must keep the PQ center and the SDR conversion for ") + c.label);
    }
    if (mixed.right.pane_label.find("SDR") == std::string::npos || mixed.left.pane_label.find("PQ signal") == std::string::npos) {
      av_frame_free(&rgb48);
      return fail("mixed layout must label PQ signal and SDR conversion separately");
    }
    av_frame_free(&rgb48);
  }
  return EXIT_SUCCESS;
}

int test_sdr_gamut_conversion() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  constexpr int kW = 16;
  constexpr int kH = 8;
  AVFrame* yuv = av_frame_alloc();
  AVFrame* rgb48 = av_frame_alloc();
  if (yuv == nullptr || rgb48 == nullptr) {
    return fail("SDR gamut fixture allocation");
  }
  yuv->width = rgb48->width = kW;
  yuv->height = rgb48->height = kH;
  yuv->format = AV_PIX_FMT_YUV420P10LE;
  rgb48->format = AV_PIX_FMT_RGB48LE;
  yuv->colorspace = AVCOL_SPC_BT709;
  yuv->color_primaries = AVCOL_PRI_BT709;
  yuv->color_trc = AVCOL_TRC_BT709;
  yuv->color_range = AVCOL_RANGE_MPEG;
  if (av_frame_get_buffer(yuv, 32) < 0 || av_frame_get_buffer(rgb48, 32) < 0) {
    av_frame_free(&yuv);
    av_frame_free(&rgb48);
    return fail("SDR gamut frame buffers");
  }
  for (int y = 0; y < kH; ++y) {
    auto* row = reinterpret_cast<uint16_t*>(yuv->data[0] + y * yuv->linesize[0]);
    for (int x = 0; x < kW; ++x) {
      row[x] = x < 4 ? 64 : (x < 12 ? 502 : 940);
    }
  }
  for (int plane = 1; plane <= 2; ++plane) {
    for (int y = 0; y < kH / 2; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(yuv->data[plane] + y * yuv->linesize[plane]);
      for (int x = 0; x < kW / 2; ++x) {
        row[x] = static_cast<uint16_t>(384 + ((plane == 1 ? x * 73 : y * 91 + x * 37) % 384));
      }
    }
  }
  hdr_metadata::validate_hdr_filtered_frame("vectorscope SDR", *yuv);
  FormatConverter converter(kW, kH, kW, kH, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
  converter(yuv, rgb48);
  rgb48->color_trc = AVCOL_TRC_BT709;
  rgb48->color_primaries = AVCOL_PRI_BT709;
  hdr_metadata::validate_hdr_converted_frame("vectorscope SDR", *rgb48);

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kW, kH, 0, 0, kW, kH);
  hdr_vectorscope::PaneVectorscope sdr_path;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*rgb48, horizon, ConversionFit::Stretch, kW, kH, sdr_path, hdr_color::kDefaultSdrWhiteNits);

  FrameHolder tagged_pq(kW, kH, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < kH; ++y) {
    const uint16_t* src = reinterpret_cast<const uint16_t*>(rgb48->data[0] + y * rgb48->linesize[0]);
    uint16_t* dst = reinterpret_cast<uint16_t*>(tagged_pq.frame->data[0] + y * tagged_pq.frame->linesize[0]);
    std::memcpy(dst, src, static_cast<size_t>(kW) * 3 * sizeof(uint16_t));
  }
  hdr_vectorscope::PaneVectorscope naive_bt2020;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*tagged_pq.frame, horizon, ConversionFit::Stretch, kW, kH, naive_bt2020);

  if (sdr_path.mode != hdr_vectorscope::PaneMode::SdrToPq || pane_bins_equal(sdr_path, naive_bt2020)) {
    return fail("SDR vectorscope path must differ from direct BT.2020 projection of the same RGB48");
  }

  hdr_vectorscope::PaneVectorscope white_100;
  hdr_vectorscope::PaneVectorscope white_203;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*rgb48, horizon, ConversionFit::Stretch, kW, kH, white_100, 100.0F);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*rgb48, horizon, ConversionFit::Stretch, kW, kH, white_203, 203.0F);
  if (pane_bins_equal(white_100, white_203)) {
    return fail("changed sdr_white_nits must move SDR vectorscope bins");
  }

  av_frame_free(&yuv);
  av_frame_free(&rgb48);
  return EXIT_SUCCESS;
}

int test_mixed_pq_hlg_panes() {
  const auto& bar = reference_bars(ReferenceTransfer::Pq58)[5];
  FrameHolder pq(16, 16, AVCOL_TRC_SMPTE2084);
  FrameHolder hlg(16, 16, AVCOL_TRC_ARIB_STD_B67);
  pq.fill_rgb(bar.r, bar.g, bar.b);
  hlg.fill_rgb(bar.r, bar.g, bar.b);
  hdr_vectorscope::VectorscopeData data;
  hdr_vectorscope::compute_vectorscope_data(*pq.frame, *hlg.frame, ConversionFit::Stretch, 16, 16, 16, 16, 0, 0, 16, 16, data);
  if (!pane_bins_equal(data.left, data.right)) {
    return fail("identical RGB48 code must bin identically on PQ and HLG panes");
  }
  const std::string title = hdr_vectorscope::build_window_title_suffix(data);
  if (title.find("BT.2020 PQ signal") == std::string::npos || title.find("BT.2020 HLG signal") == std::string::npos) {
    return fail("title suffix must contain both pane labels");
  }

  constexpr int kPaneW = 512;
  constexpr int kPaneH = 512;
  hdr_vectorscope::VectorscopeData pq_only;
  pq_only.left.mode = hdr_vectorscope::PaneMode::NativePq;
  pq_only.left.bins.assign(hdr_vectorscope::kDensityBinCount, 0);
  pq_only.shared_peak_count = 1;
  hdr_vectorscope::VectorscopeData hlg_only;
  hlg_only.left.mode = hdr_vectorscope::PaneMode::NativeHlg;
  hlg_only.left.bins.assign(hdr_vectorscope::kDensityBinCount, 0);
  hlg_only.shared_peak_count = 1;

  std::vector<uint8_t> pq_rgb;
  std::vector<uint8_t> hlg_rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::string ignored;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(pq_only, kPaneW, kPaneH, pq_rgb, layout, ignored) ||
      !hdr_vectorscope::build_hstack_vectorscope_bitmap(hlg_only, kPaneW, kPaneH, hlg_rgb, layout, ignored)) {
    return fail("reference-mark bitmap build");
  }

  const auto& pq_red = reference_bars(ReferenceTransfer::Pq58)[5];
  const auto& hlg_red = reference_bars(ReferenceTransfer::Hlg75)[5];
  const int plot_size = pane_plot_size(kPaneW, kPaneH);
  const int plot_x = pane_plot_x(kPaneW, plot_size);
  const int plot_y = pane_plot_y(kPaneH, plot_size);
  const int pq_px = contract_plot_x(pq_red.cb_idx, plot_x, plot_size);
  const int pq_py = contract_plot_y(pq_red.cr_idx, plot_y, plot_size);
  const int hlg_px = contract_plot_x(hlg_red.cb_idx, plot_x, plot_size);
  const int hlg_py = contract_plot_y(hlg_red.cr_idx, plot_y, plot_size);
  if (pq_px == hlg_px && pq_py == hlg_py) {
    return fail("PQ and HLG red reference targets must differ when transfers differ");
  }

  uint8_t pr = 0;
  uint8_t pg = 0;
  uint8_t pb = 0;
  uint8_t hr = 0;
  uint8_t hg = 0;
  uint8_t hb = 0;
  rgb_pixel_at(pq_rgb, layout.out_width, pq_px, pq_py, pr, pg, pb);
  rgb_pixel_at(hlg_rgb, layout.out_width, hlg_px, hlg_py, hr, hg, hb);
  if (pg < 180 || pb < 100 || hg < 180 || hb < 100) {
    return fail("reference marks must render at transfer-specific red targets");
  }
  return EXIT_SUCCESS;
}

int test_f2_mask_job_path() {
  VideoFrameBufferPool pool;
  AVFrame* left = make_pooled_rgb48(pool, 32, 32, AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020);
  AVFrame* right = make_pooled_rgb48(pool, 32, 32, AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020);
  hdr_scope_job::NativeHdrWaveformJob job;
  job.output_mask = hdr_scope_job::kNativeHdrOutputVectorscope;
  job.roi_x = 0;
  job.roi_y = 0;
  job.roi_w = 32;
  job.roi_h = 32;
  job.fit = ConversionFit::Stretch;
  job.left_content_w = job.right_content_w = 32;
  job.left_content_h = job.right_content_h = 32;
  job.pane_width = 256;
  job.pane_height = 256;
  if (!hdr_scope_job::fill_frame_refs(job, left, right)) {
    av_frame_free(&left);
    av_frame_free(&right);
    return fail("fill_frame_refs");
  }
  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);
  if (!completed.vectorscope.ok || !completed.vectorscope.vectorscope_data_valid) {
    av_frame_free(&left);
    av_frame_free(&right);
    return fail("F2-only job must produce vectorscope data");
  }
  if (!completed.vectorscope.rgb.empty()) {
    av_frame_free(&left);
    av_frame_free(&right);
    return fail("F2-only job must not rasterize an RGB bitmap");
  }
  if (completed.waveform.ok || completed.histogram.ok) {
    av_frame_free(&left);
    av_frame_free(&right);
    return fail("F2-only job must not compute other scopes");
  }
  av_frame_free(&left);
  av_frame_free(&right);
  return EXIT_SUCCESS;
}

int test_output_masks() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  VideoFrameBufferPool pool;
  AVFrame* left = make_pooled_rgb48(pool, 64, 64, AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020);
  AVFrame* right = make_pooled_rgb48(pool, 64, 64, AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020);
  fill_avframe_pattern(left, 1);
  fill_avframe_pattern(right, 2);

  for (uint8_t mask = 0; mask < 8; ++mask) {
    hdr_scope_job::NativeHdrWaveformJob job;
    job.output_mask = mask;
    job.roi_x = 0;
    job.roi_y = 0;
    job.roi_w = 64;
    job.roi_h = 64;
    job.fit = ConversionFit::Stretch;
    job.left_content_w = job.right_content_w = 64;
    job.left_content_h = job.right_content_h = 64;
    job.pane_width = 256;
    job.pane_height = 256;
    if (!hdr_scope_job::fill_frame_refs(job, left, right)) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("fill_frame_refs for output mask");
    }
    hdr_scope_job::NativeHdrScopeCompleted completed;
    hdr_scope_job::compute_native_hdr_scope_job(job, completed);
    const bool want_wf = (mask & hdr_scope_job::kNativeHdrOutputWaveform) != 0;
    const bool want_hist = (mask & hdr_scope_job::kNativeHdrOutputHistogram) != 0;
    const bool want_vec = (mask & hdr_scope_job::kNativeHdrOutputVectorscope) != 0;
    if (completed.waveform.ok != want_wf || completed.histogram.ok != want_hist || completed.vectorscope.ok != want_vec) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("output mask bit must gate each scope component");
    }
    if (want_wf && completed.waveform.rgb.empty()) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("waveform mask must rasterize RGB");
    }
    if (!want_wf && !completed.waveform.rgb.empty()) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("waveform mask off must leave RGB empty");
    }
    if (want_hist && !completed.histogram.histogram_data_valid) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("histogram mask must expose histogram data");
    }
    if (want_hist && !completed.histogram.rgb.empty()) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("histogram mask must not rasterize RGB in the scope job");
    }
    if (want_vec && (!completed.vectorscope.vectorscope_data_valid || !completed.vectorscope.rgb.empty())) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("vectorscope mask must expose data without RGB");
    }
    if (!want_vec && completed.vectorscope.vectorscope_data_valid) {
      av_frame_free(&left);
      av_frame_free(&right);
      return fail("vectorscope mask off must not publish vectorscope data");
    }
  }
  av_frame_free(&left);
  av_frame_free(&right);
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
    bool chroma_heavy;
    bool neutral_collision;
  };
  const Case cases[] = {
      {"PQ", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, false, false},
      {"HLG", AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020, false, false},
      {"chroma", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, true, false},
      {"neutral_collision", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, false, true},
  };
  const int sizes[][2] = {{1920, 1080}, {3840, 2160}};
  constexpr int kWarmup = 2;
  constexpr int kTimed = 5;
  std::cout << "HDR vectorscope CPU benchmark (both panes, full-frame ROI)\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";
  std::cout << "baseline=accumulate_pane_vectorscope_serial_row_scan candidate=accumulate_pane_vectorscope_optimized\n";
  for (const auto& size : sizes) {
    for (const auto& c : cases) {
      FrameHolder left(size[0], size[1], c.trc, c.primaries);
      FrameHolder right(size[0], size[1], c.trc, c.primaries);
      if (c.neutral_collision) {
        fill_neutral_collision_scene(left, 1);
        fill_neutral_collision_scene(right, 2);
      } else {
        fill_encoded_scene(left, 1, c.chroma_heavy);
        fill_encoded_scene(right, 2, c.chroma_heavy);
      }
      const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(size[0], size[1], 0, 0, size[0], size[1]);
      hdr_vectorscope::PaneVectorscope base_left;
      hdr_vectorscope::PaneVectorscope base_right;
      hdr_vectorscope::PaneVectorscope cand_left;
      hdr_vectorscope::PaneVectorscope cand_right;
      for (int i = 0; i < kWarmup; ++i) {
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], base_left);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], cand_right);
      }
      std::vector<int64_t> base_us;
      std::vector<int64_t> cand_us;
      for (int i = 0; i < kTimed; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], base_left);
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], base_right);
        base_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        const auto u0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], cand_left);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], cand_right);
        cand_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - u0).count());
      }
      if (!pane_bins_equal(base_left, cand_left) || !pane_bins_equal(base_right, cand_right) || base_left.valid_total == 0) {
        return fail("benchmark paths disagree on bins");
      }
      if (!c.neutral_collision && pane_bins_equal(base_left, base_right)) {
        return fail("benchmark panes must be distinct except for symmetric neutral-collision scenes");
      }
      const int64_t base_median = median_us(base_us);
      const int64_t cand_median = median_us(cand_us);
      std::cout << size[0] << "x" << size[1] << " " << c.label << " serial_median_us=" << base_median << " serial_spread_us=" << spread_us(base_us) << " parallel_median_us=" << cand_median
                << " parallel_spread_us=" << spread_us(cand_us) << " speedup_x=";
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
  fill_encoded_scene(cutoff, 3, true);
  const struct Cutoff {
    const char* label;
    int rows;
    int width;
  } cutoffs[] = {{"below_row_cutoff", 127, 3840}, {"below_pixel_cutoff", 128, 2047}, {"at_pixel_cutoff", 128, 2048}};
  for (const auto& cut : cutoffs) {
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(3840, 2160, 0, 0, cut.width, cut.rows);
    hdr_vectorscope::PaneVectorscope serial;
    hdr_vectorscope::PaneVectorscope policy;
    hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*cutoff.frame, horizon, ConversionFit::Stretch, 3840, 2160, serial);
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(*cutoff.frame, horizon, ConversionFit::Stretch, 3840, 2160, policy);
    const int expect = production_dispatch_slots(cut.rows, cut.width);
    if (!pane_bins_equal(serial, policy) || !dispatch_slots_are(expect)) {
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
  int64_t vectorscope_median_us{0};
  int64_t vectorscope_spread_us{0};
};

enum class ContentionScopeLoad { None, F1F3, F2, All };

ContentionWindow measure_contention_window(FrameHolder& left, FrameHolder& right, const bool serial, const ContentionScopeLoad scope_load, RowWorkers& upload_pool,
                                           hdr_native_fp16_upload::StagingBuffer& staging, hdr_color::SdrUploadLut& sdr_lut) {
  constexpr int kWidth = 3840;
  constexpr int kHeight = 2160;
  constexpr int kPaneW = 512;
  constexpr int kPaneH = 256;
  constexpr int kWindowMs = 3000;
  constexpr int64_t kIntervalUs = 250000;
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.scrgb_content_white_nits = hdr_color::platform_scrgb_content_white_nits();
  ctx.sdr_white_nits = hdr_color::kDefaultSdrWhiteNits;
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
  const auto scope_job = [&](int64_t& scope_us) {
    std::vector<uint8_t> rgb;
    hdr_luminance_waveform::HstackLayout layout;
    std::string title;
    const auto t0 = std::chrono::steady_clock::now();
    if (scope_load == ContentionScopeLoad::F1F3 || scope_load == ContentionScopeLoad::All) {
      hdr_luminance_waveform::build_hstack_waveform_bitmap(*left.frame, *right.frame, ConversionFit::Stretch, kWidth, kHeight, kWidth, kHeight, 0, 0, kWidth, kHeight, kPaneW, kPaneH, rgb, layout, title);
      hdr_luminance_histogram::PaneHistogram hleft;
      hdr_luminance_histogram::PaneHistogram hright;
      hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, left.frame->color_trc, hleft);
      hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, right.frame->color_trc, hright);
      sink.fetch_add(hleft.valid_total + hright.valid_total, std::memory_order_relaxed);
      if (!rgb.empty()) {
        sink.fetch_add(rgb.back(), std::memory_order_relaxed);
      }
    }
    if (scope_load == ContentionScopeLoad::F2 || scope_load == ContentionScopeLoad::All) {
      hdr_vectorscope::PaneVectorscope a;
      hdr_vectorscope::PaneVectorscope b;
      if (serial) {
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, a);
        hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, b);
      } else {
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, a);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, b);
      }
      sink.fetch_add(a.valid_total + b.valid_total, std::memory_order_relaxed);
    }
    scope_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
  };
  stage_pair();
  int64_t warmup_scope_us = 0;
  if (scope_load != ContentionScopeLoad::None) {
    scope_job(warmup_scope_us);
  }
  std::atomic<bool> run{true};
  std::vector<int64_t> pair_us;
  std::vector<int64_t> vectorscope_us;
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
        hdr_vectorscope::release_vectorscope_row_workers();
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
      if (scope_load == ContentionScopeLoad::None) {
        continue;
      }
      int64_t sample = 0;
      scope_job(sample);
      vectorscope_us.push_back(sample);
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(kWindowMs));
  run.store(false, std::memory_order_relaxed);
  staging_thread.join();
  scope_thread.join();
  ContentionWindow window;
  if (!pair_us.empty()) {
    window.elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(staging_end - staging_begin).count();
  }
  window.staging_pairs = static_cast<int64_t>(pair_us.size());
  window.staging_p95_us = percentile_us(pair_us, 0.95);
  window.scope_jobs = static_cast<int>(vectorscope_us.size());
  window.vectorscope_median_us = median_us(vectorscope_us);
  window.vectorscope_spread_us = spread_us(vectorscope_us);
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
  const Case cases[] = {{"PQ", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020}, {"HLG", AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020}, {"mixed_sdr_hdr", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020},
                        {"chroma", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020}, {"neutral_collision", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020}};
  const struct Mode {
    const char* label;
    ContentionScopeLoad load;
  } modes[] = {{"no_scopes", ContentionScopeLoad::None}, {"F1+F3", ContentionScopeLoad::F1F3}, {"F2", ContentionScopeLoad::F2}, {"F1+F2+F3", ContentionScopeLoad::All}};
  RowWorkers upload_pool;
  hdr_color::SdrUploadLut sdr_lut;
  std::cout << "HDR vectorscope playback contention (two 3840x2160 panes)\n";
  std::cout << "upload=stage_region full-frame scRGB, one warmed buffer, display-equivalent RowWorkers size=" << upload_pool.size() << "\n";
  std::cout << "scope=512x256 panes, modes=no_scopes/F1+F3/F2/F1+F2+F3, submit interval 250 ms, window 3000 ms, repeats=2 alternating serial then parallel\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";
  for (const auto& c : cases) {
    FrameHolder left(kWidth, kHeight, c.trc, c.primaries);
    FrameHolder right(kWidth, kHeight, std::strcmp(c.label, "mixed_sdr_hdr") == 0 ? AVCOL_TRC_BT709 : c.trc,
                     std::strcmp(c.label, "mixed_sdr_hdr") == 0 ? AVCOL_PRI_BT709 : c.primaries);
    if (std::strcmp(c.label, "chroma") == 0) {
      fill_encoded_scene(left, 1, true);
      fill_encoded_scene(right, 2, true);
    } else if (std::strcmp(c.label, "neutral_collision") == 0) {
      fill_neutral_collision_scene(left, 1);
      fill_neutral_collision_scene(right, 2);
    } else if (std::strcmp(c.label, "mixed_sdr_hdr") == 0) {
      fill_encoded_scene(left, 1, false);
      fill_encoded_scene(right, 2, false);
    } else {
      fill_encoded_scene(left, 1, false);
      fill_encoded_scene(right, 2, false);
    }
    sdr_lut.select(right.frame->color_trc, right.frame->color_primaries, hdr_color::platform_scrgb_content_white_nits(), hdr_color::kDefaultSdrWhiteNits);
    if (std::strcmp(c.label, "mixed_sdr_hdr") != 0) {
      const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
      hdr_vectorscope::PaneVectorscope serial_left;
      hdr_vectorscope::PaneVectorscope serial_right;
      hdr_vectorscope::PaneVectorscope parallel_left;
      hdr_vectorscope::PaneVectorscope parallel_right;
      hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, serial_left);
      hdr_vectorscope::accumulate_pane_vectorscope_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, serial_right);
      hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, parallel_left);
      hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, parallel_right);
      if (!pane_bins_equal(serial_left, parallel_left) || !pane_bins_equal(serial_right, parallel_right)) {
        return fail(std::string("contention paths disagree before timing for ") + c.label);
      }
    }
    hdr_native_fp16_upload::StagingBuffer staging;
    for (const auto& mode : modes) {
      for (int repeat = 0; repeat < 2; ++repeat) {
        for (const bool serial : {true, false}) {
          const ContentionWindow window = measure_contention_window(left, right, serial, mode.load, upload_pool, staging, sdr_lut);
          const double seconds = static_cast<double>(window.elapsed_us) / 1000000.0;
          const double pairs_per_s = seconds > 0.0 ? static_cast<double>(window.staging_pairs) / seconds : 0.0;
          std::cout << c.label << " " << mode.label << " repeat=" << repeat << " vectorscope=" << (serial ? "serial" : "parallel") << " elapsed_us=" << window.elapsed_us
                    << " staging_pairs=" << window.staging_pairs << " pairs_per_s=" << pairs_per_s << " staging_p95_us=" << window.staging_p95_us << " scope_jobs=" << window.scope_jobs
                    << " vectorscope_median_us=" << window.vectorscope_median_us << " vectorscope_spread_us=" << window.vectorscope_spread_us << "\n";
        }
      }
    }
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(const int argc, char** argv) {
  struct ReleaseWorkers {
    ~ReleaseWorkers() {
      hdr_vectorscope::release_vectorscope_row_workers();
      hdr_luminance_histogram::release_histogram_row_workers();
    }
  } release_workers;
  if (argc > 1 && std::string(argv[1]) == "--benchmark") {
    return run_benchmark();
  }
  if (argc > 1 && std::string(argv[1]) == "--contention") {
    return run_contention();
  }
  hdr_color::ensure_pq_rgb48_lut_initialized();
  const int tests[] = {
      test_bt2111_oracle_bars(),
      test_wrong_reference_bars_differ(),
      test_boundary_counterexample(),
      test_half_bin_oracle_pixels(),
      test_complete_grid_oracle(),
      test_worker_identity(),
      test_presentation_density_max(),
      test_unavailable_labels(),
      test_converter_hdr_native_bins(),
      test_sdr_primaries_expected_bins(),
      test_sdr_gamut_conversion(),
      test_mixed_pq_hlg_panes(),
      test_f2_mask_job_path(),
      test_output_masks(),
  };
  for (const int code : tests) {
    if (code != EXIT_SUCCESS) {
      return EXIT_FAILURE;
    }
  }
  std::cout << "test_hdr_vectorscope: OK\n";
  return EXIT_SUCCESS;
}