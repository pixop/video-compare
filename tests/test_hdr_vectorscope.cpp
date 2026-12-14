#include "hdr_color.h"
#include "hdr_luminance_waveform.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
extern "C" {
#include <libavutil/imgutils.h>
}

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

void check(bool ok, const char* msg) {
  if (!ok) {
    throw std::runtime_error(msg);
  }
}

struct FrameHolder {
  AVFrame* frame{nullptr};

  FrameHolder(int w, int h, AVColorTransferCharacteristic trc, AVColorPrimaries primaries = AVCOL_PRI_BT2020) {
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

hdr_luminance_waveform::WaveformHorizon full_horizon(const AVFrame& frame) {
  return hdr_luminance_waveform::shared_waveform_horizon(frame.width, frame.height, 0, 0, frame.width, frame.height);
}

void test_neutral_centers() {
  FrameHolder pq(8, 8, AVCOL_TRC_SMPTE2084);
  const uint16_t gray = 32768;
  pq.fill_rgb(gray, gray, gray);
  hdr_vectorscope::PaneVectorscope pane;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, full_horizon(*pq.frame), ConversionFit::Stretch, pq.frame->width, pq.frame->height, pane);
  check(pane.valid_total == static_cast<uint64_t>(pq.frame->width * pq.frame->height), "neutral valid total");
  const int neutral = hdr_vectorscope::kNeutralBin + hdr_vectorscope::kNeutralBin * hdr_vectorscope::kGridSize;
  check(pane.bins[static_cast<size_t>(neutral)] == pane.valid_total, "neutral PQ centers");
}

void test_rgb_endpoints() {
  FrameHolder pq(4, 4, AVCOL_TRC_SMPTE2084);
  pq.fill_rgb(65535, 0, 0);
  hdr_vectorscope::PaneVectorscope red;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, full_horizon(*pq.frame), ConversionFit::Stretch, pq.frame->width, pq.frame->height, red);
  float cb = 0.0F;
  float cr = 0.0F;
  hdr_vectorscope::bt2020_rgb_unit_to_cb_cr(1.0F, 0.0F, 0.0F, cb, cr);
  const int idx = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::quantize_cb_cr_axis_to_bin(cb), hdr_vectorscope::quantize_cb_cr_axis_to_bin(cr));
  check(red.bins[static_cast<size_t>(idx)] == red.valid_total, "full red bin");
  check(cb < 0.0F && cr > 0.45F, "full red Cb/Cr signs");

  pq.fill_rgb(0, 0, 65535);
  hdr_vectorscope::PaneVectorscope blue;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, full_horizon(*pq.frame), ConversionFit::Stretch, pq.frame->width, pq.frame->height, blue);
  hdr_vectorscope::bt2020_rgb_unit_to_cb_cr(0.0F, 0.0F, 1.0F, cb, cr);
  const int bidx = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::quantize_cb_cr_axis_to_bin(cb), hdr_vectorscope::quantize_cb_cr_axis_to_bin(cr));
  check(blue.bins[static_cast<size_t>(bidx)] == blue.valid_total, "full blue bin");
  check(cb > 0.45F && cr < 0.0F, "full blue Cb/Cr signs");
}

void test_bt2111_bars_match_projection() {
  const auto& bars = hdr_vectorscope::bt2111_chromatic_bar_targets_pq();
  for (const auto& bar : bars) {
    const int idx = hdr_vectorscope::flat_index_from_rgb48(bar.r, bar.g, bar.b);
    const int expected = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::quantize_cb_cr_axis_to_bin(bar.cb), hdr_vectorscope::quantize_cb_cr_axis_to_bin(bar.cr));
    if (idx != expected) {
      throw std::runtime_error(std::string("BT.2111 bar ") + bar.name);
    }
  }
}

void test_pq_hlg_identical_bins_for_same_rgb() {
  FrameHolder pq(16, 16, AVCOL_TRC_SMPTE2084);
  pq.fill_rgb(50000, 30000, 10000);
  FrameHolder hlg(16, 16, AVCOL_TRC_ARIB_STD_B67);
  hlg.fill_rgb(50000, 30000, 10000);
  hdr_vectorscope::PaneVectorscope pq_pane;
  hdr_vectorscope::PaneVectorscope hlg_pane;
  const auto horizon = full_horizon(*pq.frame);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, horizon, ConversionFit::Stretch, pq.frame->width, pq.frame->height, pq_pane);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*hlg.frame, horizon, ConversionFit::Stretch, hlg.frame->width, hlg.frame->height, hlg_pane);
  check(pq_pane.bins == hlg_pane.bins, "identical native RGB codes give identical PQ/HLG bins");
}

void test_worker_identity() {
  FrameHolder pq(97, 53, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < pq.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(pq.frame->data[0] + y * pq.frame->linesize[0]);
    for (int x = 0; x < pq.frame->width; ++x) {
      const uint16_t r = static_cast<uint16_t>((x * 701 + y * 997) % 65536);
      const uint16_t g = static_cast<uint16_t>((x * 409 + y * 311) % 65536);
      const uint16_t b = static_cast<uint16_t>((x * 173 + y * 821) % 65536);
      row[x * 3 + 0] = r;
      row[x * 3 + 1] = g;
      row[x * 3 + 2] = b;
    }
  }
  const auto horizon = full_horizon(*pq.frame);
  hdr_vectorscope::PaneVectorscope ref;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, horizon, ConversionFit::Stretch, pq.frame->width, pq.frame->height, ref);
  for (int workers : {1, 2, 3, 4}) {
    hdr_vectorscope::PaneVectorscope got;
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*pq.frame, horizon, ConversionFit::Stretch, pq.frame->width, pq.frame->height, got, workers);
    check(got.bins == ref.bins, "worker bins match scalar reference");
    check(got.valid_total == ref.valid_total, "worker valid_total matches scalar reference");
  }
}

void test_sdr_derived_not_raw() {
  FrameHolder sdr(8, 8, AVCOL_TRC_BT709, AVCOL_PRI_BT709);
  sdr.fill_rgb(65535, 0, 0);
  hdr_vectorscope::PaneVectorscope derived;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*sdr.frame, full_horizon(*sdr.frame), ConversionFit::Stretch, sdr.frame->width, sdr.frame->height, derived);
  check(derived.plot_transfer == hdr_vectorscope::PanePlotTransfer::SdrDerivedPq, "SDR pane uses derived PQ path");
  const int raw_idx = hdr_vectorscope::flat_index_from_rgb48(65535, 0, 0);
  check(derived.bins[static_cast<size_t>(raw_idx)] != derived.valid_total, "SDR does not plot raw BT.709 codes as BT.2020");
}

void test_bt601_unavailable() {
  FrameHolder pane(4, 4, AVCOL_TRC_BT709, AVCOL_PRI_BT470BG);
  hdr_vectorscope::PaneVectorscope qual;
  hdr_vectorscope::qualify_pane(*pane.frame, qual);
  check(qual.status == hdr_vectorscope::PaneStatus::Unavailable, "BT.601 unavailable");
}

void test_scope_job_mask() {
  FrameHolder left(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder right(32, 32, AVCOL_TRC_ARIB_STD_B67);
  left.fill_rgb(40000, 40000, 40000);
  right.fill_rgb(20000, 50000, 30000);
  hdr_scope_job::NativeHdrWaveformJob job;
  job.output_mask = hdr_scope_job::kNativeHdrOutputVectorscope;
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
  check(hdr_scope_job::fill_frame_refs(job, left.frame, right.frame), "fill_frame_refs");
  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);
  check(completed.vectorscope.ok, "vectorscope job ok");
  check(completed.vectorscope.vectorscope_data_valid, "vectorscope data valid");
  check(!completed.waveform.ok && !completed.histogram.ok, "F2-only skips F1/F3");
}

int run_tests() {
  test_neutral_centers();
  test_rgb_endpoints();
  test_bt2111_bars_match_projection();
  test_pq_hlg_identical_bins_for_same_rgb();
  test_worker_identity();
  test_sdr_derived_not_raw();
  test_bt601_unavailable();
  test_scope_job_mask();
  return EXIT_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  try {
    return run_tests();
  } catch (const std::exception& e) {
    return fail(e.what());
  }
}