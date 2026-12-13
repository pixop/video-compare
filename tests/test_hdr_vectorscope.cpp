#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "hdr_luminance_waveform.h"
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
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
  } hlg_bars[] = {{721, 64, 64, 101, 32}, {64, 721, 64, 59, 216}, {64, 64, 721, 224, 136}, {64, 673, 673, 153, 217}, {673, 64, 673, 192, 46}, {673, 673, 64, 39, 121}};
  for (const auto& bar : hlg_bars) {
    const auto o = oracle_project(narrow10_to_rgb48(bar.r10), narrow10_to_rgb48(bar.g10), narrow10_to_rgb48(bar.b10));
    if (o.cb != bar.cb || o.cr != bar.cr) {
      return fail("HLG bar oracle");
    }
  }
  const Bar pq_bars[] = {{573, 64, 64, 107, 54}, {64, 573, 64, 74, 196}, {64, 64, 573, 202, 134}, {64, 525, 525, 147, 195}, {525, 64, 525, 177, 66}, {525, 525, 64, 61, 123}};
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
  hdr_vectorscope::PaneVectorscope scalar;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, scalar);
  for (int workers : {1, 2, 3, 4}) {
    hdr_vectorscope::PaneVectorscope parallel;
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 17, 13, parallel, workers);
    if (!panes_equal(scalar, parallel) || !bins_sum_to_valid(parallel)) {
      return fail("worker count must match scalar reference");
    }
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

int main() {
  if (test_reference_coordinates() != EXIT_SUCCESS) {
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