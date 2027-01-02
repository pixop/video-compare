#include "hdr_scope_job.h"

namespace hdr_scope_job {

bool FrameRef::adopt_ref(const AVFrame* src) {
  clear();

  if (src == nullptr) {
    return false;
  }

  frame = av_frame_alloc();
  if (frame == nullptr) {
    return false;
  }

  if (av_frame_ref(frame, src) < 0) {
    av_frame_free(&frame);
    frame = nullptr;
    return false;
  }

  return true;
}

void FrameRef::clear() {
  if (frame != nullptr) {
    av_frame_unref(frame);
    av_frame_free(&frame);

    frame = nullptr;
  }
}

FrameRef::~FrameRef() {
  clear();
}

FrameRef::FrameRef(FrameRef&& other) noexcept : frame(other.frame) {
  other.frame = nullptr;
}

FrameRef& FrameRef::operator=(FrameRef&& other) noexcept {
  if (this != &other) {
    clear();
    frame = other.frame;

    other.frame = nullptr;
  }

  return *this;
}

bool fill_frame_refs(NativeHdrWaveformJob& job, const AVFrame* left, const AVFrame* right) {
  if (!job.left.adopt_ref(left) || !job.right.adopt_ref(right)) {
    job.left.clear();
    job.right.clear();
    return false;
  }

  return true;
}

bool job_roi_valid(const NativeHdrWaveformJob& job) {
  return job.roi_w > 0 && job.roi_h > 0;
}

}  // namespace hdr_scope_job