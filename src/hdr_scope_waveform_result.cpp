#include "hdr_scope_waveform_result.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_waveform.h"
#include "hdr_vectorscope.h"
#include "hdr_metadata.h"
#include "hdr_scope_job.h"
#include "scope_window.h"

namespace hdr_scope_job {

namespace {

ScopeWindow::Roi clamp_roi_to_frame(const ScopeWindow::Roi& roi, const int frame_w, const int frame_h) {
  if (frame_w <= 0 || frame_h <= 0) {
    return {0, 0, 0, 0};
  }
  const int x = std::max(0, std::min(roi.x, frame_w - 1));
  const int y = std::max(0, std::min(roi.y, frame_h - 1));
  const int w = std::max(1, std::min(roi.w, frame_w - x));
  const int h = std::max(1, std::min(roi.h, frame_h - y));
  return {x, y, w, h};
}

}  // namespace

bool rasterize_native_hdr_waveform(const NativeHdrWaveformJob& job, NativeHdrWaveformResult& out) {
  out = NativeHdrWaveformResult{};
  out.epoch = job.epoch;
  out.submit_seq = job.submit_seq;
  out.left_key = job.left_key;
  out.right_key = job.right_key;
  if (job.left.frame == nullptr || job.right.frame == nullptr || !job_roi_valid(job)) {
    return false;
  }
  const ScopeWindow::Roi job_roi{job.roi_x, job.roi_y, job.roi_w, job.roi_h};
  const ScopeWindow::Roi roi_effective = clamp_roi_to_frame(job_roi, job.left.frame->width, job.left.frame->height);
  if (roi_effective.w <= 0 || roi_effective.h <= 0) {
    return false;
  }
  hdr_luminance_waveform::HstackLayout layout;
  if (!hdr_luminance_waveform::build_hstack_waveform_bitmap(*job.left.frame, *job.right.frame, job.fit, job.left_content_w, job.left_content_h, job.right_content_w, job.right_content_h, roi_effective.x,
                                                            roi_effective.y, roi_effective.w, roi_effective.h, job.pane_width, job.pane_height, out.rgb, layout, out.title_suffix, job.sdr_white_nits)) {
    return false;
  }
  out.width = layout.out_width;
  out.height = layout.out_height;
  out.ok = true;
  return true;
}

bool rasterize_native_hdr_histogram(const NativeHdrWaveformJob& job, NativeHdrHistogramResult& out) {
  out = NativeHdrHistogramResult{};
  out.epoch = job.epoch;
  out.submit_seq = job.submit_seq;
  out.left_key = job.left_key;
  out.right_key = job.right_key;
  if (job.left.frame == nullptr || job.right.frame == nullptr || !job_roi_valid(job)) {
    return false;
  }
  hdr_luminance_histogram::HistogramData data;
  hdr_luminance_histogram::compute_histogram_data(*job.left.frame, *job.right.frame, job.fit, job.left_content_w, job.left_content_h, job.right_content_w, job.right_content_h, job.roi_x, job.roi_y, job.roi_w,
                                                  job.roi_h, data, job.sdr_white_nits);
  out.histogram_data = data;
  out.histogram_data_valid = true;
  out.percent_axis_ceiling = hdr_luminance_histogram::shared_percent_axis_ceiling(data);
  out.left_trc = hdr_metadata::is_native_comparison_transfer(job.left.frame->color_trc) ? job.left.frame->color_trc : AVCOL_TRC_UNSPECIFIED;
  out.right_trc = hdr_metadata::is_native_comparison_transfer(job.right.frame->color_trc) ? job.right.frame->color_trc : AVCOL_TRC_UNSPECIFIED;
  out.title_suffix = hdr_luminance_histogram::build_window_title_suffix(out.left_trc, out.right_trc, data);
  out.width = job.pane_width * 2;
  out.height = job.pane_height;
  out.ok = true;
  return true;
}

bool compute_native_hdr_vectorscope(const NativeHdrWaveformJob& job, NativeHdrVectorscopeResult& out) {
  out = NativeHdrVectorscopeResult{};
  out.epoch = job.epoch;
  out.submit_seq = job.submit_seq;
  out.left_key = job.left_key;
  out.right_key = job.right_key;
  if (job.left.frame == nullptr || job.right.frame == nullptr || !job_roi_valid(job)) {
    return false;
  }
  hdr_vectorscope::compute_vectorscope_data(*job.left.frame, *job.right.frame, job.fit, job.left_content_w, job.left_content_h, job.right_content_w, job.right_content_h, job.roi_x, job.roi_y, job.roi_w,
                                            job.roi_h, out.vectorscope_data, job.sdr_white_nits);
  out.vectorscope_data_valid = true;
  out.title_suffix = hdr_vectorscope::build_window_title_suffix(out.vectorscope_data);
  out.width = job.pane_width * 2;
  out.height = job.pane_height;
  hdr_luminance_waveform::HstackLayout layout;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(out.vectorscope_data, job.pane_width, job.pane_height, out.rgb, layout, out.title_suffix)) {
    return false;
  }
  out.width = layout.out_width;
  out.height = layout.out_height;
  out.ok = true;
  return true;
}

void compute_native_hdr_scope_job(const NativeHdrWaveformJob& job, NativeHdrScopeCompleted& out) {
  out = NativeHdrScopeCompleted{};
  if ((job.output_mask & kNativeHdrOutputWaveform) != 0) {
    rasterize_native_hdr_waveform(job, out.waveform);
  }
  if ((job.output_mask & kNativeHdrOutputHistogram) != 0) {
    rasterize_native_hdr_histogram(job, out.histogram);
  }
  if ((job.output_mask & kNativeHdrOutputVectorscope) != 0) {
    compute_native_hdr_vectorscope(job, out.vectorscope);
  }
}

}  // namespace hdr_scope_job