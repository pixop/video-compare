#pragma once
#include <cstdint>
#include <utility>

// Hold at most one filtered frame per input, only during a mouse seek.
// The comparison timeline uses microseconds relative to the stream start.
template <class Frame>
class ClickLanding {
 public:
  void reset() {
    previous_.reset();
    active_ = false;
  }
  void start(int64_t target) {
    reset();
    target_ = target;
    active_ = true;
  }
  template <class Push>
  bool submit(Frame&& current, const Push& push) {
    if (active_) {
      if (current->pts < target_) {
        previous_ = std::move(current);
        return true;
      }
      active_ = false;
      // For a tie use the earlier picture. Preserve the next picture for playback.
      if (previous_ && (uint64_t(target_) - uint64_t(previous_->pts)) <=
                           (uint64_t(current->pts) - uint64_t(target_))) {
        if (!push(std::move(previous_))) {
          return false;
        }
      }
      previous_.reset();
    }
    return push(std::move(current));
  }
  template <class Push>
  void finish(const Push& push) {
    // A click in the last frame interval has no later picture to bracket it.
    if (active_ && previous_) {
      push(std::move(previous_));
    }
    reset();
  }

 private:
  int64_t target_{0};
  bool active_{false};
  Frame previous_{};
};
