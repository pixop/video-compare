#pragma once

#include <atomic>
#include <cstdint>
#include <limits>

enum class MediaFrameCardinality { Unknown, SingleFrame, MultiFrame };

// Only the active decoder writes the observations for an input. Decoder
// ownership can change while all workers are idle during a seek.
class MediaFrameDetectionState {
 public:
  MediaFrameCardinality cardinality() const { return cardinality_.load(std::memory_order_relaxed); }

  void note_frame(int64_t pts) {
    if (cardinality() == MediaFrameCardinality::MultiFrame) {
      return;
    }

    saw_frame_ = true;

    if (first_pts_ == std::numeric_limits<int64_t>::min()) {
      first_pts_ = pts;
    } else if (pts != first_pts_) {
      cardinality_.store(MediaFrameCardinality::MultiFrame, std::memory_order_relaxed);
    }
  }

  void finish_decode(bool reached_eof, int64_t stream_start_pts) {
    // A seek also drains the decoder. A subsequent read of just the last
    // picture cannot establish that the entire input is a still image.
    if (reached_eof && saw_frame_ && (initial_pass_ || first_pts_ == stream_start_pts) && cardinality() == MediaFrameCardinality::Unknown) {
      cardinality_.store(MediaFrameCardinality::SingleFrame, std::memory_order_relaxed);
    }

    initial_pass_ = false;
    saw_frame_ = false;
  }

 private:
  std::atomic<MediaFrameCardinality> cardinality_{MediaFrameCardinality::Unknown};
  int64_t first_pts_ = std::numeric_limits<int64_t>::min();
  bool initial_pass_ = true;
  bool saw_frame_ = false;
};
