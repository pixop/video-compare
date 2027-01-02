#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>
#include "ffmpeg.h"
#include "playback_timing.h"

namespace playback_seek {

inline bool same_frame_grid(AVRational a, AVRational b, int64_t offset = 0) {
  // Matroska stores the default frame duration in nanoseconds. FFmpeg can
  // report 60000/1001 as 19001/317 after remuxing the same pictures.
  if (a.num <= 0 || a.den <= 0 || b.num <= 0 || b.den <= 0 || std::abs(av_q2d(av_inv_q(a)) - av_q2d(av_inv_q(b))) > 1e-9) {
    return false;
  }

  // A fractional-frame shift can put the two targets on opposite sides
  // of a midpoint even at identical rates.
  if (offset == 0) {
    return true;
  }

  const AVRational period = av_inv_q(a);
  const int64_t frames = av_rescale_q(offset, AV_R_MICROSECONDS, period);

  return playback_timing::pts_distance(offset, av_rescale_q(frames, period, AV_R_MICROSECONDS)) <= 1;
}

// A measured 24 fps interval can be 41 or 42 ms. Multiplying that
// rounding error by 100 frames can move a later seek to another picture.
// Use the output rate only when the observed cadence agrees with it.
inline int64_t frame_shift_delta(int frames, int64_t offset, AVRational rate, int64_t measured_us, uint64_t error_us) {
  const AVRational period = av_inv_q(rate);

  if (rate.num <= 0 || rate.den <= 0 || playback_timing::pts_distance(measured_us, av_rescale_q(1, period, AV_R_MICROSECONDS)) > error_us + 1) {
    return frames * measured_us;
  }

  // Subtract rounded endpoints so repeated +/- shifts do not drift.
  const int64_t start = av_rescale_q(offset, AV_R_MICROSECONDS, period);

  const int64_t before = av_rescale_q(start, period, AV_R_MICROSECONDS);
  const int64_t after = av_rescale_q(av_sat_add64(start, frames), period, AV_R_MICROSECONDS);

  return av_sat_sub64(after, before);
}

// Keep only the last picture before the target until the next filtered PTS
// is known. Discard preroll before conversion, even on variable-rate inputs.
template <typename Frame>
class NearestFrame {
 public:
  void reset(int64_t target = AV_NOPTS_VALUE, uint64_t rounding_us = 0) {
    target_ = target;
    rounding_us_ = rounding_us;
    previous_.reset();
    before_ = after_ = AV_NOPTS_VALUE;
    prefer_later_ = false;
  }

  // Called after both queues have delivered their first picture. Borrow the
  // finer clock's decision only if both ends of the interval match.
  bool take_next(int64_t first_pts, const NearestFrame& finer, int64_t offset = 0) const {
    if (before_ == AV_NOPTS_VALUE || first_pts != before_) {
      return false;
    }

    const bool match =
        finer.before_ != AV_NOPTS_VALUE && playback_timing::pts_distance(before_, av_sat_add64(finer.before_, offset)) <= rounding_us_ && playback_timing::pts_distance(after_, av_sat_add64(finer.after_, offset)) <= rounding_us_;

    return match ? finer.prefer_later_ : prefer_later_;
  }

  // An empty frame drains the last candidate at EOF.
  template <typename Push>
  bool submit(Frame&& frame, const Push& push) {
    if (target_ != AV_NOPTS_VALUE) {
      if (frame && frame->pts < target_) {
        previous_ = std::move(frame);
        return true;
      }

      // Publish the interval before the first push. Each endpoint can move
      // by rounding_us_, so only a near tie may need one extra picture.
      bool keep_previous = !frame;

      if (previous_ && frame) {
        before_ = previous_->pts;
        after_ = frame->pts;

        const auto early = playback_timing::pts_distance(before_, target_);
        const auto late = playback_timing::pts_distance(after_, target_);

        prefer_later_ = early > late;
        keep_previous = !prefer_later_ || early - late <= 2 * rounding_us_;
      }

      target_ = AV_NOPTS_VALUE;

      if (previous_ && keep_previous && !push(std::move(previous_))) {
        previous_.reset();
        return false;
      }

      previous_.reset();
    }

    return !frame || push(std::move(frame));
  }

 private:
  int64_t target_{AV_NOPTS_VALUE};
  Frame previous_{};
  uint64_t rounding_us_{};
  int64_t before_{AV_NOPTS_VALUE};
  int64_t after_{AV_NOPTS_VALUE};
  bool prefer_later_{};
};

struct SeekSideInput {
  float start_time;
  int64_t first_pts;  // INT64_MIN when unknown
  int64_t delta_pts;
  bool single_frame;
  float duration_seconds{0.0F};  // Zero when unknown
};

struct SeekRequest {
  float seek_relative;
  bool seek_from_start;

  bool force_seek_current_position;
  bool all_sides_multi_frame;
  int shift_right_frames;

  double shortest_duration;

  int64_t left_pts;

  int64_t unadjusted_static_right_time_shift;
  AVRational time_shift_multiplier;

  SeekSideInput left;
  std::vector<SeekSideInput> rights;
};

// Keep a shifted comparison inside the common range. Duration includes
// the last picture's display time, so use its estimated start at the end.
inline int64_t clamp_to_overlap(const SeekRequest& request, int64_t target) {
  const int64_t shift = request.unadjusted_static_right_time_shift;

  if (shift == 0) {
    return target;
  }

  const auto last_pts = [](const SeekSideInput& input) -> int64_t {
    if (input.duration_seconds <= 0) {
      return INT64_MAX;
    }

    const int64_t duration = std::llround(static_cast<double>(input.duration_seconds) * AV_TIME_BASE);

    return std::max<int64_t>(0, duration - std::max<int64_t>(0, input.delta_pts));
  };

  const int64_t first = std::max<int64_t>(0, av_sat_sub64(0, shift));
  int64_t last = last_pts(request.left);

  for (const auto& right : request.rights) {
    last = std::min(last, av_sat_sub64(last_pts(right), shift));
  }

  return first <= last ? std::max(first, std::min(target, last)) : AV_NOPTS_VALUE;
}

struct RightSeekTarget {
  float target_position;
  float restore_position;
};

struct SeekPlan {
  float left_target_position;
  float left_restore_position;
  std::vector<RightSeekTarget> rights;
  bool backward;
};

inline SeekPlan plan_seek(const SeekRequest& request) {
  float seek_relative = request.seek_relative;

  SeekPlan plan;
  plan.left_restore_position = request.left_pts * AV_TIME_TO_SEC + request.left.start_time;

  const float min_left_position = (request.left.first_pts > INT64_MIN) ? (request.left.first_pts * AV_TIME_TO_SEC + request.left.start_time) : request.left.start_time;

  if (request.seek_from_start && !request.left.single_frame) {
    plan.left_target_position = request.shortest_duration * seek_relative + request.left.start_time;
  } else {
    if (request.left.single_frame) {
      seek_relative = request.left.delta_pts * AV_TIME_TO_SEC;
    }

    plan.left_target_position = plan.left_restore_position + seek_relative;
  }

  plan.left_target_position = std::max(plan.left_target_position, min_left_position);

  plan.backward = request.seek_from_start || (seek_relative < 0.0F) || (request.shift_right_frames != 0) || (request.force_seek_current_position && request.all_sides_multi_frame);

  plan.rights.reserve(request.rights.size());

  for (const SeekSideInput& right : request.rights) {
    RightSeekTarget target;
    target.restore_position = request.left_pts * AV_TIME_TO_SEC + right.start_time;

    const float min_right_position = (right.first_pts > INT64_MIN) ? (right.first_pts * AV_TIME_TO_SEC + right.start_time) : right.start_time;

    if (request.seek_from_start && !right.single_frame) {
      target.target_position = request.shortest_duration * seek_relative + right.start_time;
    } else {
      if (right.single_frame) {
        seek_relative = right.delta_pts * AV_TIME_TO_SEC;
      }

      target.target_position = target.restore_position + seek_relative;
    }

    target.target_position = std::max(target.target_position, min_right_position);

    target.target_position += request.unadjusted_static_right_time_shift * AV_TIME_TO_SEC;
    target.target_position += static_cast<float>(playback_timing::calculate_dynamic_time_shift(request.time_shift_multiplier, (target.target_position - right.start_time) / AV_TIME_TO_SEC, false)) * AV_TIME_TO_SEC;

    plan.rights.push_back(target);
  }

  return plan;
}

inline int64_t compute_post_seek_static_right_time_shift(int64_t shift) {
  if (shift > 0) {
    shift = ((shift / 1000) + 2) * 1000;
  } else if (shift < 0) {
    shift = ((shift / 1000) - 2) * 1000;
  }

  return shift;
}

}  // namespace playback_seek
