#include "hdr_scope_waveform_result.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_waveform.h"
#include "hdr_metadata.h"
#include "hdr_scope_channels.h"
#include "hdr_vectorscope.h"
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

template <typename Result>
bool prepare_result(const NativeHdrWaveformJob& job, Result& out) {
  out = Result{};
  out.epoch = job.epoch;
  out.submit_seq = job.submit_seq;
  out.left_key = job.left_key;
  out.right_key = job.right_key;

  return job.left.frame && job.right.frame && job_roi_valid(job);
}

void prepare_histogram(const NativeHdrWaveformJob& job, NativeHdrHistogramResult& out) {
  out.channels = {job.options.color_modes.histogram, job.options.histogram.component};
  out.histograms.resize(out.channels.count());
  out.left_trc = hdr_metadata::is_native_comparison_transfer(job.left.frame->color_trc) ? job.left.frame->color_trc : AVCOL_TRC_UNSPECIFIED;
  out.right_trc = hdr_metadata::is_native_comparison_transfer(job.right.frame->color_trc) ? job.right.frame->color_trc : AVCOL_TRC_UNSPECIFIED;
  out.width = job.pane_width * 2;
  out.height = job.pane_height;
}

void finish_histogram(NativeHdrHistogramResult& out) {
  out.percent_axis_ceiling = 0;

  for (const auto& data : out.histograms) {
    out.percent_axis_ceiling = std::max(out.percent_axis_ceiling, hdr_luminance_histogram::shared_percent_axis_ceiling(data));
  }

  out.ok = true;
}

void prepare_waveform(const NativeHdrWaveformJob& job, NativeHdrWaveformResult& out) {
  out.channels = {job.options.color_modes.waveform, job.options.waveform.component};
  out.transfers = {{job.left.frame->color_trc, job.right.frame->color_trc}};
}

}  // namespace

bool rasterize_native_hdr_waveform(const NativeHdrWaveformJob& job, NativeHdrWaveformResult& out) {
  if (!prepare_result(job, out)) {
    return false;
  }

  prepare_waveform(job, out);

  if (out.channels.mode != ScopeColorMode::Luminance) {
    scan_channels(job, nullptr, &out);
    return out.ok;
  }

  const ScopeWindow::Roi job_roi{job.roi_x, job.roi_y, job.roi_w, job.roi_h};
  const ScopeWindow::Roi roi_effective = clamp_roi_to_frame(job_roi, job.left.frame->width, job.left.frame->height);

  if (roi_effective.w <= 0 || roi_effective.h <= 0) {
    return false;
  }

  hdr_luminance_waveform::HstackLayout layout;

  if (!hdr_luminance_waveform::build_hstack_waveform_bitmap(
          *job.left.frame,
          *job.right.frame,
          job.fit,
          job.left_content_w,
          job.left_content_h,
          job.right_content_w,
          job.right_content_h,
          roi_effective.x,
          roi_effective.y,
          roi_effective.w,
          roi_effective.h,
          job.pane_width,
          job.pane_height,
          out.rgb,
          layout,
          out.stats,
          job.levels,
          job.options.waveform)) {
    return false;
  }

  out.width = layout.out_width;
  out.height = layout.out_height;
  out.ok = true;

  return true;
}

bool rasterize_native_hdr_histogram(const NativeHdrWaveformJob& job, NativeHdrHistogramResult& out) {
  if (!prepare_result(job, out)) {
    return false;
  }

  prepare_histogram(job, out);

  if (out.channels.mode == ScopeColorMode::Luminance) {
    hdr_luminance_histogram::compute_histogram_data(
        *job.left.frame,
        *job.right.frame,
        job.fit,
        job.left_content_w,
        job.left_content_h,
        job.right_content_w,
        job.right_content_h,
        job.roi_x,
        job.roi_y,
        job.roi_w,
        job.roi_h,
        out.histograms.front(),
        job.levels,
        job.options.histogram.max_nits);
  } else {
    scan_channels(job, &out, nullptr);
  }

  finish_histogram(out);
  return true;
}

bool rasterize_native_hdr_vectorscope(const NativeHdrWaveformJob& job, NativeHdrVectorscopeResult& out) {
  if (!prepare_result(job, out)) {
    return false;
  }

  out.vectorscope_data = std::make_unique<hdr_vectorscope::VectorscopeData>();
  hdr_vectorscope::compute_vectorscope_data(
      *job.left.frame,
      *job.right.frame,
      job.fit,
      job.left_content_w,
      job.left_content_h,
      job.right_content_w,
      job.right_content_h,
      job.roi_x,
      job.roi_y,
      job.roi_w,
      job.roi_h,
      *out.vectorscope_data,
      job.levels,
      job.options.color_modes.vectorscope);
  out.ok = true;

  return true;
}

void compute_native_hdr_scope_job(const NativeHdrWaveformJob& job, NativeHdrScopeCompleted& out) {
  out = NativeHdrScopeCompleted{};

  const bool waveform = job.output_mask & kNativeHdrOutputWaveform;
  const bool histogram = job.output_mask & kNativeHdrOutputHistogram;

  if (waveform && histogram && job.options.color_modes.waveform != ScopeColorMode::Luminance && job.options.color_modes.waveform == job.options.color_modes.histogram) {
    if (prepare_result(job, out.histogram) && prepare_result(job, out.waveform)) {
      prepare_histogram(job, out.histogram);
      prepare_waveform(job, out.waveform);
      scan_channels(job, &out.histogram, &out.waveform);
      finish_histogram(out.histogram);
    }
  } else {
    if (waveform) {
      rasterize_native_hdr_waveform(job, out.waveform);
    }

    if (histogram) {
      rasterize_native_hdr_histogram(job, out.histogram);
    }
  }

  if ((job.output_mask & kNativeHdrOutputVectorscope) != 0) {
    rasterize_native_hdr_vectorscope(job, out.vectorscope);
  }
}

}  // namespace hdr_scope_job