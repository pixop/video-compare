// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// FIPC/3.4 scheduling and timing. Shared by the sender and coordinator.
#pragma once

#include "fipc_frame.hpp"

#include <cmath>

namespace fipc {

// MOS uses the source height supplied for this side, never the canvas or ROI.
inline const char* cvqa_mos_method(uint64_t height) {
  if (height == 1080 || height == 2160) return "anchor";
  return height < 1080 || height > 2160 ? "extrapolated" : "interpolated";
}

// Returned in metric order at END after validating the complete timeline.
inline bool deferred(const std::string& name) { return name == "vmaf" || name == "xpsnr" || name == "cvvdp"; }

inline bool sequence_metric(const std::string& name) {
  return deferred(name) || pu21(name) || name == "psnr" || name == "ssim" || name == "msssim" || name == "cvqa-hdr-nr";
}

inline bool psnr_metric(const std::string& name) {
  return name == "psnr" || name == "pu21-psnr" || name == "xpsnr";
}

constexpr uint64_t chipqa_min_frames = 5;

inline bool pooled_only(const std::string& name, bool windows) {
  return name == "hdr-chipqa" || (name == "simplevqa" && !windows);
}

inline bool supports_qcs(const std::string& name, bool windows) {
  return name != "cambi" && !pooled_only(name, windows);
}

using Bounds = std::pair<double, double>;

inline Bounds default_bounds(const std::string& metric) {
  if (metric == "simplevqa") return {1, 5};
  if (metric == "cvqa-hdr-nr" || metric == "cvvdp") return {0, 10};
  if (metric == "vmaf") return {70, 100};
  if (psnr_metric(metric)) return {30, 50};
  return {0.8, 1};
}

inline std::string decimal(double value) {
  std::ostringstream s;
  s.imbue(std::locale::classic());
  s << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
  return s.str();
}

struct Rate {
  uint64_t num = 0, den = 1, tick_us = 1;

  // Mirror adapter.sampling_plan. Python rounds fps ties to even, then
  // rounds the interval half up. Zero means no usable schedule.
  uint64_t interval(double seconds) const {
    if (!num || !den || !(seconds > 0)) return 0;
    const auto whole = num / den, twice = 2 * (num % den);
    const auto rounded = whole + (twice > den || (twice == den && (whole & 1)));
    if (!rounded || seconds > double(max_frames) / rounded) return 0;
    return std::max<uint64_t>(1, static_cast<uint64_t>(std::floor(seconds * rounded + 0.5)));
  }

  double seconds(uint64_t frames) const { return static_cast<double>(frames) * den / num; }

  // Check every timestamp against the origin, not just against the
  // previous delta. Two endpoints may round by half a source tick each.
  bool matches(int64_t first, int64_t pts, uint64_t index) const {
    if (!num || first == INT64_MIN || pts == INT64_MIN || pts < first) return false;
    const auto elapsed = static_cast<uint64_t>(pts) - static_cast<uint64_t>(first);
    return std::abs(static_cast<double>(elapsed) - seconds(index) * 1000000.0) <= tick_us + 1;
  }
};

// The standard adapter uses one interval per rounded second. The short
// comparison mode uses complete, non-overlapping SlowFast inputs.
constexpr uint64_t simple_window = 32;
struct SimpleSchedule {
  bool fixed = false;
  uint64_t step = 0;
  uint64_t minimum() const { return fixed ? 1 : 8; }

  static SimpleSchedule make(Rate rate, bool fixed) {
    return {fixed, fixed ? simple_window : rate.interval(1)};
  }
};

struct Schedule {
  uint64_t step = 0;
  bool midpoint(uint64_t index, uint64_t count) const {
    return step && index % step == step / 2 && (!count || index / step < count / step);
  }
  bool complete(uint64_t index) const { return step && (index + 1) % step == 0; }
  uint64_t sample_index(uint64_t last) const { return last + 1 - step + step / 2; }
};

}  // namespace fipc
