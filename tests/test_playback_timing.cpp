#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include "playback_timing.h"

static int failures = 0;

static void expect_i64(const char* label, const int64_t got, const int64_t expected) {
  if (got != expected) {
    std::fprintf(stderr, "FAIL %s: expected %lld, got %lld\n", label, static_cast<long long>(expected), static_cast<long long>(got));
    failures++;
    return;
  }

  std::printf("PASS %s -> %lld\n", label, static_cast<long long>(got));
}

static void expect_bool(const char* label, const bool got, const bool expected) {
  if (got != expected) {
    std::fprintf(stderr, "FAIL %s: expected %d, got %d\n", label, static_cast<int>(expected), static_cast<int>(got));
    failures++;
    return;
  }

  std::printf("PASS %s -> %s\n", label, got ? "true" : "false");
}

int main() {
  using playback_timing::calculate_dynamic_time_shift;
  using playback_timing::comparison_tick_us;
  using playback_timing::compute_frame_delay;
  using playback_timing::compute_min_delta;
  using playback_timing::is_behind;
  using playback_timing::is_in_sync;
  using playback_timing::normalized_delta;
  using playback_timing::time_ms_to_av_time;
  using playback_timing::within_half_frame;

  // At x1/2 a 60 fps Matroska clock can span 134 ms over eight frames.
  // Its 33.5 ms average on the comparison timeline still matches 30 fps.
  expect_bool("scaled 60 fps clock matches 30 fps", 33500 - 33333 <= comparison_tick_us(1000, {1, 2}) / 8, true);
  expect_i64("double speed tick", comparison_tick_us(1000, {2, 1}), 500);
  expect_i64("cap coarse clock before scaling", comparison_tick_us(40000, {1, 2}), 2000);

  expect_i64("min delta equal 25fps", compute_min_delta(40000, 40000), 32000);
  expect_i64("min delta truncation", compute_min_delta(40000, 33333), 26666);
  expect_i64("min delta both zero", compute_min_delta(0, 0), 0);

  expect_bool("equal PTS is not behind", is_behind(1000000, 1000000, 32000), false);
  expect_bool("31000 us behind stays in tolerance", is_behind(1000000, 1031000, 32000), false);
  expect_bool("40000 us behind is behind", is_behind(1000000, 1040000, 32000), true);
  expect_bool("ahead is not behind", is_behind(1040000, 1000000, 32000), false);

  expect_bool("1/480 floor 2ms", is_behind(1000000, 1002000, 0), false);
  expect_bool("1/480 floor 3ms", is_behind(1000000, 1003000, 0), true);
  expect_bool("1/480 floor last in-tolerance microsecond", is_behind(-2083, 0, 0), false);
  expect_bool("1/480 floor first late microsecond", is_behind(-2084, 0, 0), true);
  expect_bool("large signed PTS difference", is_behind(INT64_MIN + 1, INT64_MAX, 32000), true);

  for (const int64_t origin : {0LL, 43200000000LL, -43200000000LL}) {
    expect_bool("strict tolerance at any origin", is_behind(origin, origin + 31990, 32000), false);
    expect_bool("one microsecond outside tolerance", is_behind(origin, origin + 31991, 32000), true);
    expect_bool("one 240 fps frame outside tolerance", is_in_sync(origin, origin + 4167, 4167, 4167), false);

    expect_bool("nearest 60 fps frame may lead", within_half_frame(origin, origin + 8334, 16667), true);
    expect_bool("nearest 60 fps frame may lag", within_half_frame(origin, origin - 8334, 16667), true);
    expect_bool("33 ms interval before a 34 ms gap", within_half_frame(origin, origin - 17000, 33000, 1000), true);
    expect_bool("34 ms gap after the midpoint", within_half_frame(origin, origin + 17000, 33500, 1000), true);
    expect_bool("outside the rounding allowance", within_half_frame(origin, origin + 17001, 33000, 1000), false);

    expect_bool("reference rounds to milliseconds", within_half_frame(origin, origin - 17000, 33333, 1, 1000), true);
    expect_bool("opposite rounding at 60 fps", within_half_frame(origin, origin + 9000, 16667, 1000, 1000), true);
    expect_bool("both rounding allowances capped", within_half_frame(origin, origin + 9334, 16667, 40000, 40000), false);

    expect_bool("fine timestamps keep the tighter tolerance", within_half_frame(origin, origin + 17000, 33333, 1), false);
    expect_bool("frame-based clock cannot hide a full frame", within_half_frame(origin, origin + 40000, 40000, 40000), false);
    expect_bool("a full frame behind requires catch-up", within_half_frame(origin, origin - 16667, 16667), false);
  }

  expect_bool("in sync 31000 us", is_in_sync(0, 31000, 40000, 40000), true);
  expect_bool("out of sync 40000 us", is_in_sync(0, 40000, 40000, 40000), false);
  expect_bool("out of sync 40000 us swapped", is_in_sync(40000, 0, 40000, 40000), false);

  expect_i64("frame delay prefers larger", compute_frame_delay(40000, 33333), 40000);
  expect_i64("frame delay reversed", compute_frame_delay(33333, 40000), 40000);

  expect_i64("normalized positive", normalized_delta(40000), 40000);
  expect_i64("normalized zero", normalized_delta(0), 10000);
  expect_i64("normalized negative", normalized_delta(-1), 10000);

  expect_i64("2.5 ms to AV time", time_ms_to_av_time(2.5), 2500);
  expect_i64("-2.5 ms to AV time", time_ms_to_av_time(-2.5), -2500);
  expect_i64("0.5 ms to AV time", time_ms_to_av_time(0.5), 500);

  expect_i64("unity multiplier", calculate_dynamic_time_shift(AVRational{1, 1}, 1000000, false), 0);
  expect_i64("forward 1001/1000", calculate_dynamic_time_shift(AVRational{1001, 1000}, 1000000, false), 1000);
  expect_i64("inverse 1001/1000", calculate_dynamic_time_shift(AVRational{1001, 1000}, 1000000, true), 999);

  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return EXIT_FAILURE;
  }

  std::printf("All playback timing tests passed\n");

  return EXIT_SUCCESS;
}
