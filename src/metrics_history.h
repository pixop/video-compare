#pragma once

#include <deque>
#include <functional>
#include "frame_metadata.h"
#include "pixvqa_client.h"

namespace metrics {

// The playback deques own the pictures. This index records only finalized
// comparison positions. Catch-up may replace an unfinalized front in place.
class History {
 public:
  struct Position {
    uint64_t serial, slot;
    int64_t pts, duration, shift;
    fipc::Rate rate;
    std::string left_key, right_key;
  };

  void clear() {
    positions_.clear();
    displayed_ = 0;
  }

  void advance(size_t retained) {
    ++slot_;

    while (!positions_.empty() && slot_ - positions_.front().slot >= retained) {
      positions_.pop_front();
    }
  }

  bool finalized() const { return !positions_.empty() && positions_.back().slot == slot_; }

  void finalize(const AVFrame* left, const AVFrame* right, int64_t pts, int64_t duration, int64_t shift, fipc::Rate rate) {
    if (finalized()) {
      return;
    }

    if (!positions_.empty() && pts != INT64_MIN && positions_.back().pts == pts) {
      // A repeated instant can occupy a new slot without adding a sample.
      positions_.pop_back();
      --serial_;
    }

    positions_.push_back({++serial_, slot_, pts, duration, shift, rate, FrameMetadata::make_frame_key(left), FrameMetadata::make_frame_key(right)});
  }

  void displayed(size_t offset) {
    displayed_ = 0;

    for (auto it = positions_.rbegin(); it != positions_.rend(); ++it) {
      const auto at = slot_ - it->slot;

      if (at == offset) {
        displayed_ = it->serial;
      }

      if (at >= offset) {
        break;
      }
    }
  }

  const Position* get(uint64_t serial) const {
    if (positions_.empty() || serial < oldest() || serial > newest()) {
      return nullptr;
    }

    return &positions_[static_cast<size_t>(serial - oldest())];
  }

  size_t offset(const Position& position) const { return static_cast<size_t>(slot_ - position.slot); }

  uint64_t oldest() const { return positions_.empty() ? 0 : positions_.front().serial; }

  uint64_t newest() const { return positions_.empty() ? 0 : positions_.back().serial; }

  uint64_t displayed() const { return displayed_; }

 private:
  std::deque<Position> positions_;
  uint64_t slot_{0}, serial_{0}, displayed_{0};
};

// Resolve keys again at submission. A slot number alone never establishes
// alignment and raw AVFrame pointers do not survive a playback iteration.
struct Window {
  const History& history;
  std::function<std::pair<const AVFrame*, const AVFrame*>(size_t)> at;

  bool read(uint64_t serial, bool swapped, pixvqa_ipc::PairView& pair) const {
    const auto* pos = history.get(serial);
    if (!pos) {
      return false;
    }

    auto frames = at(history.offset(*pos));

    if (!frames.first || !frames.second || FrameMetadata::make_frame_key(frames.first) != pos->left_key || FrameMetadata::make_frame_key(frames.second) != pos->right_key) {
      return false;
    }

    if (swapped) {
      std::swap(frames.first, frames.second);
    }

    pair = {frames.first, frames.second, pos->pts, pos->duration, pos->shift};
    return true;
  }
};

}  // namespace metrics
