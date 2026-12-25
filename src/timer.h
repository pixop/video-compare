#pragma once
#include <chrono>
#include <cstdint>

class Timer {
 private:
  std::chrono::steady_clock::time_point target_time_;

  int64_t proportional_{};
  int64_t integral_{};
  int64_t derivative_{};

  constexpr static double P{0.0};
  constexpr static double I{-1.0};
  constexpr static double D{0.0};

 public:
  Timer();

  void reset();
  void update();

  int64_t us_until_target();

  void shift_target(int64_t period);
  void wait(const int64_t period);
  void update_error();

 private:
  int64_t adjust() const;
};
