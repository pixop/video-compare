#pragma once

#include <algorithm>
#include <cstdint>
#include "ffmpeg.h"

namespace playback_timing {

constexpr int64_t sync_floor_us = AV_TIME_BASE / 480;

inline uint64_t pts_distance(int64_t first, int64_t second) {
  // Subtracting floating point positions loses precision on long timelines.
  // The ordered unsigned difference also handles negative PTS.
  return static_cast<uint64_t>(std::max(first, second)) - static_cast<uint64_t>(std::min(first, second));
}

inline bool is_behind(int64_t frame1_pts, int64_t frame2_pts, int64_t delta_pts) {
  constexpr int64_t margin_us = 10;

  const int64_t tolerance = std::max(delta_pts, sync_floor_us + margin_us) - margin_us;

  return frame1_pts < frame2_pts && pts_distance(frame1_pts, frame2_pts) > static_cast<uint64_t>(tolerance);
}

// Cap coarse source clocks before mapping them to the comparison timeline.
inline int64_t comparison_tick_us(int64_t source_tick_us, AVRational multiplier) {
  return av_rescale(std::min<int64_t>(source_tick_us, 1000), multiplier.den, multiplier.num);
}

inline bool within_half_frame(int64_t reference_pts, int64_t pts, int64_t duration, int64_t tick_us = 0, int64_t reference_tick_us = 0) {
  // Each PTS can round by half a tick in opposite directions.
  const int64_t rounding_us = std::max<int64_t>(1, std::min<int64_t>(tick_us / 2, 500) + std::min<int64_t>(reference_tick_us / 2, 500));

  return pts_distance(reference_pts, pts) <= static_cast<uint64_t>(std::max(sync_floor_us, duration / 2 + rounding_us));
}

inline int64_t compute_min_delta(const int64_t delta_left_pts, const int64_t delta_right_pts) {
  return std::min(delta_left_pts, delta_right_pts) * 8 / 10;
}

inline bool is_in_sync(const int64_t left_pts, const int64_t right_pts, const int64_t delta_left_pts, const int64_t delta_right_pts) {
  const int64_t min_delta = compute_min_delta(delta_left_pts, delta_right_pts);

  return !is_behind(left_pts, right_pts, min_delta) && !is_behind(right_pts, left_pts, min_delta);
}

inline int64_t compute_frame_delay(const int64_t left_pts, const int64_t right_pts) {
  return std::max(left_pts, right_pts);
}

inline int64_t time_ms_to_av_time(const double time_ms) {
  return time_ms * MILLISEC_TO_AV_TIME;
}

inline int64_t calculate_dynamic_time_shift(const AVRational& multiplier, const int64_t original_pts, const bool inverse) {
  if (multiplier.num == multiplier.den) {
    return 0;
  }

  // Calculate the time shift as the difference between original and scaled PTS
  const int64_t time_shift =
      inverse ? (original_pts - av_rescale_q(original_pts, AVRational{multiplier.den, multiplier.num}, AVRational{1, 1})) : (av_rescale_q(original_pts, AVRational{multiplier.num, multiplier.den}, AVRational{1, 1}) - original_pts);

  return time_shift;
}

inline int64_t normalized_delta(const int64_t delta) {
  return delta > 0 ? delta : 10000;
}

}  // namespace playback_timing
