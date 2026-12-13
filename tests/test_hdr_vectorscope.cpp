#include "format_converter.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "hdr_luminance_waveform.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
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

GridCoord oracle_project(uint16_t r, uint16_t g, uint16_t b) {
  constexpr float kNorm = 1.0F / 65535.0F;
  const float rf = r * kNorm;
  const float gf = g * kNorm;
  const float bf = b * kNorm;
  const float y = 0.2627F * rf + 0.6780F * gf + 0.0593F * bf;
  const float cb = (bf - y) / 1.8814F;
  const float cr = (rf - y) / 1.4746F;
  auto clamp = [](int v) {
    if (v < 0) {
      return 0;
    }
    if (v > 256) {
      return 256;
    }
    return v;
  };
  GridCoord out;
  out.cb = clamp(static_cast<int>(std::lround(128.0F + 256.0F * cb)));
  out.cr = clamp(static_cast<int>(std::lround(128.0F - 256.0F * cr)));
  return out;
}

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

bool accumulate_matches_scalar_reference(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int cw, int ch, int workers) {
  hdr_vectorscope::PaneVectorscope scalar;
  hdr_vectorscope::PaneVectorscope candidate;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(frame, horizon, fit, cw, ch, scalar);
  hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(frame, horizon, fit, cw, ch, candidate, workers);
  return panes_equal(scalar, candidate) && bins_sum_to_valid(candidate);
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
  hdr_vectorscope::PaneVectorscope scalar;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, scalar);
  for (int workers : {0, 1, 2, 3, 4}) {
    if (!accumulate_matches_scalar_reference(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, workers)) {
      return fail("worker count must match scalar reference");
    }
  }
  if (!accumulate_matches_scalar_reference(*frame.frame, horizon, ConversionFit::Native, 17, 13, 0)) {
    return fail("automatic workers on native-fit frame must match scalar");
  }
  FrameHolder neutral(64, 64, AVCOL_TRC_SMPTE2084);
  neutral.fill_rgb(32768, 32768, 32768);
  const auto neutral_horizon = hdr_luminance_waveform::shared_waveform_horizon(64, 64, 0, 0, 64, 64);
  hdr_vectorscope::PaneVectorscope collision;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*neutral.frame, neutral_horizon, ConversionFit::Stretch, 64, 64, collision);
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
  return EXIT_SUCCESS;
}

bool encode_rgb48_patch_yuv_mpeg(AVFrame* yuv, const int x, const int y, const uint16_t r, const uint16_t g, const uint16_t b) {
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
  (void)x;
  (void)y;
  SwsContext* ctx = sws_getContext(rgb->width, rgb->height, AV_PIX_FMT_RGB48LE, yuv->width, yuv->height, AV_PIX_FMT_YUV420P10LE, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (ctx == nullptr) {
    av_frame_free(&rgb);
    return false;
  }
  const int* coeffs = sws_getCoefficients(SWS_CS_BT2020);
  sws_setColorspaceDetails(ctx, coeffs, 1, coeffs, 0, 0, 1 << 16, 1 << 16);
  const int ret = sws_scale(ctx, rgb->data, rgb->linesize, 0, rgb->height, yuv->data, yuv->linesize);
  sws_freeContext(ctx);
  av_frame_free(&rgb);
  if (ret <= 0) {
    return false;
  }
  yuv->color_range = AVCOL_RANGE_MPEG;
  yuv->color_primaries = AVCOL_PRI_BT2020;
  yuv->color_trc = AVCOL_TRC_SMPTE2084;
  yuv->colorspace = AVCOL_SPC_BT2020_NCL;
  return true;
}

int test_format_converter_chroma_patch() {
  constexpr int kW = 16;
  constexpr int kH = 8;
  const uint16_t r = narrow10_to_rgb48(573);
  const uint16_t g = narrow10_to_rgb48(721);
  const uint16_t b = narrow10_to_rgb48(64);
  AVFrame* yuv = av_frame_alloc();
  yuv->width = kW;
  yuv->height = kH;
  yuv->format = AV_PIX_FMT_YUV420P10LE;
  if (av_image_alloc(yuv->data, yuv->linesize, kW, kH, AV_PIX_FMT_YUV420P10LE, 32) < 0) {
    return fail("yuv alloc");
  }
  if (!encode_rgb48_patch_yuv_mpeg(yuv, 0, 0, r, g, b)) {
    return fail("yuv encode");
  }
  FormatConverter narrow_converter(kW, kH, kW, kH, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT2020_NCL, AVCOL_RANGE_MPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
  AVFrame* rgb = av_frame_alloc();
  if (av_image_alloc(rgb->data, rgb->linesize, kW, kH, AV_PIX_FMT_RGB48LE, 32) < 0) {
    return fail("rgb alloc");
  }
  rgb->width = kW;
  rgb->height = kH;
  rgb->format = AV_PIX_FMT_RGB48LE;
  narrow_converter(yuv, rgb);
  rgb->color_primaries = AVCOL_PRI_BT2020;
  rgb->color_trc = AVCOL_TRC_SMPTE2084;
  rgb->color_range = AVCOL_RANGE_JPEG;
  FrameHolder direct(kW, kH, AVCOL_TRC_SMPTE2084);
  direct.fill_rgb(r, g, b);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kW, kH, 0, 0, kW, kH);
  hdr_vectorscope::PaneVectorscope direct_pane;
  hdr_vectorscope::PaneVectorscope converted_pane;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*direct.frame, horizon, ConversionFit::Stretch, kW, kH, direct_pane);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*rgb, horizon, ConversionFit::Stretch, kW, kH, converted_pane);
  if (direct_pane.valid_total == 0 || converted_pane.valid_total == 0) {
    return fail("chroma patch must accumulate");
  }
  const int expect_idx = hdr_vectorscope::bin_index_from_grid(oracle_project(r, g, b).cb, oracle_project(r, g, b).cr);
  const uint64_t direct_peak = direct_pane.bins[static_cast<size_t>(expect_idx)];
  const uint64_t converted_peak = converted_pane.bins[static_cast<size_t>(expect_idx)];
  if (direct_peak == 0 || converted_peak == 0) {
    return fail("chroma patch must hit expected bin");
  }
  const double rel = std::fabs(static_cast<double>(converted_peak) - static_cast<double>(direct_peak)) / static_cast<double>(direct_peak);
  if (rel > 0.08) {
    return fail("converter patch must match scalar within YUV quantization tolerance");
  }
  av_freep(&yuv->data[0]);
  av_frame_free(&yuv);
  av_freep(&rgb->data[0]);
  av_frame_free(&rgb);
  return EXIT_SUCCESS;
}

int64_t median_us(const std::vector<int64_t>& samples) {
  if (samples.empty()) {
    return 0;
  }
  std::vector<int64_t> sorted = samples;
  std::sort(sorted.begin(), sorted.end());
  return sorted[sorted.size() / 2];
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
      const int t = static_cast<int>((x * 19 + y * 23 + seed * 37) % 880);
      row[x * 3 + 0] = narrow10_to_rgb48(64 + t);
      row[x * 3 + 1] = narrow10_to_rgb48(64 + ((t + 131) % 880));
      row[x * 3 + 2] = narrow10_to_rgb48(64 + ((t + 271) % 880));
    }
  }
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
      FrameHolder neutral(size[0], size[1], trc);
      neutral.fill_rgb(32768, 32768, 32768);
      hdr_vectorscope::PaneVectorscope collision;
      const auto t0 = std::chrono::steady_clock::now();
      hdr_vectorscope::accumulate_pane_vectorscope_optimized(*neutral.frame, horizon, ConversionFit::Stretch, size[0], size[1], collision);
      const auto collision_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
      const char* label = trc == AVCOL_TRC_SMPTE2084 ? "PQ" : "HLG";
      std::cout << size[0] << "x" << size[1] << " " << label << " serial_median_us=" << median_us(serial_us) << " serial_spread_us=" << spread_us(serial_us)
                << " optimized_median_us=" << median_us(opt_us) << " optimized_spread_us=" << spread_us(opt_us) << " neutral_collision_us=" << collision_us << "\n";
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
  if (test_reference_coordinates() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_bin_boundaries_and_extrema() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_fit_parity_stretch_native() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_format_converter_chroma_patch() != EXIT_SUCCESS) {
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