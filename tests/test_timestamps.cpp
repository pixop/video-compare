#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include "ffmpeg.h"
#include "string_utils.h"

int main() {
  AVFrame frame{};
  frame.pts = 3503500;

  if (format_position(ffmpeg::pts_in_secs(&frame), true) != "3.504") {
    std::fprintf(stderr, "FAIL HUD timestamp at a half millisecond\n");
    return EXIT_FAILURE;
  }

  if (format_position(43200.001, false) != "12:00:00.001" || format_position(-59.9996, true) != "-01:00.000" || format_duration(2500000.123) != "694:26:40.123") {
    std::fprintf(stderr, "FAIL long or rounded timestamp formatting\n");
    return EXIT_FAILURE;
  }

  const struct {
    const char* text;
    int64_t milliseconds;
  } offsets[] = {
      {"-0:00.080", -80},
      {"-1:30.5", -90500},
      {"-01:02:03.004", -3723004},
      {"+0:01.001", 1001},
      {"1.001", 1001},
      {"-.080", -80},
      {"0", 0},
  };

  for (const auto& test : offsets) {
    if (parse_time_shift_offset_ms(test.text) != test.milliseconds) {
      std::fprintf(stderr, "FAIL incorrect time shift for %s\n", test.text);
      return EXIT_FAILURE;
    }
  }

  for (const char* invalid : {"", "-", "1:", "1::2", "1a:02", "1:-2", "--1", "nan", "inf", "1e500", "1e15"}) {
    try {
      parse_time_shift_offset_ms(invalid);
      std::fprintf(stderr, "FAIL unexpected time shift accepted: %s\n", invalid);

      return EXIT_FAILURE;
    } catch (const std::logic_error&) {
    }
  }

  if (std::abs(parse_timestamp_for_seek_seconds("00:00:05.208") - 5.2085) > 1e-10 || std::abs(parse_timestamp_for_seek_seconds("00:00:05.208333") - 5.208333) > 1e-10) {
    std::fprintf(stderr, "FAIL clipboard seek precision\n");
    return EXIT_FAILURE;
  }

  std::puts("PASS signed time shifts and clipboard timestamps");

  return EXIT_SUCCESS;
}
