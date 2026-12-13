#include "hdr_color.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "hdr_vectorscope_color.h"
#include "hdr_luminance_waveform.h"
#include "video_frame_buffer_pool.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
extern "C" {
#include <libavutil/imgutils.h>
}

namespace {

using namespace hdr_vectorscope_color;

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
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

uint64_t pane_bin_sum(const hdr_vectorscope::PaneVectorscope& pane) {
  uint64_t sum = 0;
  for (uint64_t c : pane.bins) {
    sum += c;
  }
  return sum;
}

bool bins_equal(const hdr_vectorscope::PaneVectorscope& a, const hdr_vectorscope::PaneVectorscope& b) {
  if (a.bins.size() != b.bins.size()) {
    return false;
  }
  for (size_t i = 0; i < a.bins.size(); ++i) {
    if (a.bins[i] != b.bins[i]) {
      return false;
    }
  }
  return a.valid_total == b.valid_total;
}

int test_pq_hlg_identical_projection() {
  const auto& bar = reference_bars(ReferenceTransfer::Pq58)[5];  // red
  FrameHolder pq(4, 4, AVCOL_TRC_SMPTE2084);
  FrameHolder hlg(4, 4, AVCOL_TRC_ARIB_STD_B67);
  pq.fill_rgb(bar.r, bar.g, bar.b);
  hlg.fill_rgb(bar.r, bar.g, bar.b);
  hdr_vectorscope::PaneVectorscope pq_out;
  hdr_vectorscope::PaneVectorscope hlg_out;
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(4, 4, 0, 0, 4, 4);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, horizon, ConversionFit::Stretch, 4, 4, pq_out);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*hlg.frame, horizon, ConversionFit::Stretch, 4, 4, hlg_out);
  if (!bins_equal(pq_out, hlg_out)) {
    return fail("identical PQ/HLG code triplets must bin identically");
  }
  return EXIT_SUCCESS;
}

int test_neutral_and_primaries() {
  FrameHolder neutral(8, 8, AVCOL_TRC_SMPTE2084);
  neutral.fill_rgb(38565, 38565, 38565);
  hdr_vectorscope::PaneVectorscope pane;
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(8, 8, 0, 0, 8, 8);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*neutral.frame, horizon, ConversionFit::Stretch, 8, 8, pane);
  const int center = flat_bin_index(kNeutralIndex, kNeutralIndex);
  if (pane.bins[static_cast<size_t>(center)] != pane.valid_total) {
    return fail("neutral gray must land at center bin only");
  }

  const auto& red = reference_bars(ReferenceTransfer::Pq58)[5];
  const auto& blue = reference_bars(ReferenceTransfer::Pq58)[6];
  FrameHolder red_frame(4, 4, AVCOL_TRC_SMPTE2084);
  FrameHolder blue_frame(4, 4, AVCOL_TRC_SMPTE2084);
  red_frame.fill_rgb(red.r, red.g, red.b);
  blue_frame.fill_rgb(blue.r, blue.g, blue.b);
  hdr_vectorscope::PaneVectorscope red_pane;
  hdr_vectorscope::PaneVectorscope blue_pane;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*red_frame.frame, horizon, ConversionFit::Stretch, 4, 4, red_pane);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*blue_frame.frame, horizon, ConversionFit::Stretch, 4, 4, blue_pane);
  const int red_bin = flat_bin_index(red.cb_idx, red.cr_idx);
  const int blue_bin = flat_bin_index(blue.cb_idx, blue.cr_idx);
  if (red_pane.bins[static_cast<size_t>(red_bin)] != red_pane.valid_total) {
    return fail("PQ red bar must hit independent oracle bin");
  }
  if (blue_pane.bins[static_cast<size_t>(blue_bin)] != blue_pane.valid_total) {
    return fail("PQ blue bar must hit independent oracle bin");
  }
  if (red.cb >= 0.0F || blue.cr >= 0.0F) {
    return fail("red expects negative Cb; blue expects negative Cr in oracle");
  }
  return EXIT_SUCCESS;
}

int test_bt2111_oracle_bars() {
  for (const ReferenceTransfer transfer : {ReferenceTransfer::Pq58, ReferenceTransfer::Hlg75}) {
    const auto& bars = reference_bars(transfer);
    for (const ReferenceBar& bar : bars) {
      const Bt2020CbCr xy = project_rgb48_signal(bar.r, bar.g, bar.b);
      if (std::abs(xy.cb - bar.cb) > 1e-4F || std::abs(xy.cr - bar.cr) > 1e-4F) {
        return fail(std::string("oracle coordinate mismatch for ") + bar.name);
      }
      int cb_idx = 0;
      int cr_idx = 0;
      signal_to_bin_indices(xy.cb, xy.cr, cb_idx, cr_idx);
      if (cb_idx != bar.cb_idx || cr_idx != bar.cr_idx) {
        return fail(std::string("oracle bin mismatch for ") + bar.name);
      }
    }
  }
  return EXIT_SUCCESS;
}

int test_worker_identity() {
  FrameHolder frame(127, 129, AVCOL_TRC_SMPTE2084);
  const auto& yellow = reference_bars(ReferenceTransfer::Pq58)[1];
  frame.fill_rgb(yellow.r, yellow.g, yellow.b);
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(frame.frame->width, frame.frame->height, 0, 0, frame.frame->width, frame.frame->height);
  hdr_vectorscope::PaneVectorscope baseline;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, frame.frame->width, frame.frame->height, baseline);
  for (int workers : {1, 2, 3, 4}) {
    hdr_vectorscope::PaneVectorscope parallel;
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, frame.frame->width, frame.frame->height, parallel, workers);
    if (!bins_equal(baseline, parallel)) {
      return fail("worker accumulation must match scalar for pool size " + std::to_string(workers));
    }
    if (pane_bin_sum(parallel) != parallel.valid_total) {
      return fail("bin sum must equal valid total");
    }
  }
  return EXIT_SUCCESS;
}

int test_f2_mask_job_path() {
  VideoFrameBufferPool pool;
  AVFrame* left = av_frame_alloc();
  AVFrame* right = av_frame_alloc();
  pool.allocate(left, 32, 32, AV_PIX_FMT_RGB48LE);
  pool.allocate(right, 32, 32, AV_PIX_FMT_RGB48LE);
  left->color_trc = right->color_trc = AVCOL_TRC_SMPTE2084;
  left->color_primaries = right->color_primaries = AVCOL_PRI_BT2020;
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
    return fail("fill_frame_refs");
  }
  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);
  if (!completed.vectorscope.ok) {
    return fail("F2-only job must produce vectorscope");
  }
  if (completed.waveform.ok || completed.histogram.ok) {
    return fail("F2-only job must not rasterize other scopes");
  }
  av_frame_free(&left);
  av_frame_free(&right);
  return EXIT_SUCCESS;
}

int test_presentation_square_axes() {
  hdr_vectorscope::VectorscopeData data;
  const auto& red = reference_bars(ReferenceTransfer::Pq58)[5];
  data.left.mode = hdr_vectorscope::PaneMode::NativePq;
  data.left.bins.assign(hdr_vectorscope::kDensityBinCount, 0);
  data.right = data.left;
  const int bin = flat_bin_index(red.cb_idx, red.cr_idx);
  data.left.bins[static_cast<size_t>(bin)] = 16;
  data.left.valid_total = 16;
  data.right.bins[static_cast<size_t>(bin)] = 16;
  data.right.valid_total = 16;
  data.shared_peak_count = 16;
  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::string title;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(data, 256, 256, rgb, layout, title)) {
    return fail("bitmap build");
  }
  int bright = 0;
  for (uint8_t v : rgb) {
    if (v > 40) {
      ++bright;
    }
  }
  if (bright < 4) {
    return fail("bitmap must contain visible trace and graticule marks");
  }
  return EXIT_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  const int tests[] = {
      test_pq_hlg_identical_projection(),
      test_neutral_and_primaries(),
      test_bt2111_oracle_bars(),
      test_worker_identity(),
      test_f2_mask_job_path(),
      test_presentation_square_axes(),
  };
  for (int code : tests) {
    if (code != EXIT_SUCCESS) {
      return EXIT_FAILURE;
    }
  }
  std::cout << "test_hdr_vectorscope: OK\n";
  return EXIT_SUCCESS;
}