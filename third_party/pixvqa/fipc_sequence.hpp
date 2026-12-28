// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// FIPC/3.4 metric contracts and scheduling. Shared by the sender and coordinator.
#pragma once

#include "fipc_frame.hpp"

#include <cmath>

namespace fipc {

using Bounds = std::pair<double, double>;

// Public result semantics. READY lists the subset available in this build.
// QCS bounds describe the quality scale, never a validity or clipping range.
struct MetricContract {
  enum Input { Pair, DeferredPair, PairSequence, Side, SideSequence };
  enum Scale { Similarity, Psnr, SignedPsnr, Model, Jod, Banding };

  const char* name;
  Input input;
  Scale scale;
  const char* pooling;
  Bounds qcs;

  bool independent() const { return input == Side || input == SideSequence; }
  bool sequence_only() const { return input == PairSequence || input == SideSequence; }
  bool deferred() const { return input == DeferredPair || input == PairSequence; }
  bool has_qcs_range() const { return qcs.first < qcs.second; }
  bool lower_is_better() const { return scale == Banding; }
  bool allows_perfect() const { return scale == Psnr || scale == SignedPsnr; }

  // Model-dependent limits are enforced by the worker with the loaded model.
  bool accepts(double value) const {
    if (!std::isfinite(value)) return false;
    switch (scale) {
      case Similarity: return value >= -1.00001 && value <= 1.00001;
      case Psnr:
      case Banding: return value >= 0;
      case Jod: return value <= 10;
      default: return true;
    }
  }
};

inline const auto& metric_contracts() {
  using M = MetricContract;
  static constexpr M metrics[] = {
      {"psnr",        M::Pair,         M::Psnr,       "mean-mse",            {30, 50}},
      {"ssim",        M::Pair,         M::Similarity, "mean",                {0.8, 1}},
      {"msssim",      M::Pair,         M::Similarity, "mean",                {0.8, 1}},
      {"pu21-psnr",   M::Pair,         M::SignedPsnr, "mean-mse",            {30, 50}},
      {"pu21-ssim",   M::Pair,         M::Similarity, "mean",                {0.8, 1}},
      {"pu21-msssim", M::Pair,         M::Similarity, "mean",                {0.8, 1}},
      {"cvqa-hdr-nr", M::Side,         M::Model,      "calibrated-raw-mean", {0, 10}},
      {"xpsnr",       M::PairSequence, M::SignedPsnr, "pooled-distortion",   {30, 50}},
      {"vmaf",        M::DeferredPair, M::Model,      "mean",                {70, 100}},
      {"cambi",       M::Side,         M::Banding,    "mean",                {}},
      {"simplevqa",   M::SideSequence, M::Model,      "mean-fp32",           {1, 5}},
      {"cvvdp",       M::DeferredPair, M::Jod,        "cvvdp-jod",           {0, 10}},
      {"hdr-chipqa",  M::SideSequence, M::Model,      "sequence-regression", {}},
  };
  return metrics;
}

inline const MetricContract* find_metric(const std::string& name) {
  for (const auto& metric : metric_contracts())
    if (name == metric.name) return &metric;
  return nullptr;
}

inline const MetricContract& contract(const std::string& name) {
  const auto* metric = find_metric(name);
  if (!metric) throw std::runtime_error("FIPC/3: unknown metric " + name);
  return *metric;
}

// Returned in metric order at END after validating the complete timeline.
inline bool deferred(const std::string& name) {
  const auto* metric = find_metric(name);
  return metric && metric->deferred();
}

constexpr uint64_t chipqa_min_frames = 5;

inline bool pooled_only(const std::string& name, bool windows) {
  return name == "hdr-chipqa" || (name == "simplevqa" && !windows);
}

inline bool supports_qcs(const std::string& name, bool windows) {
  const auto* metric = find_metric(name);
  return metric && metric->has_qcs_range() && !pooled_only(name, windows);
}

inline Bounds default_bounds(const std::string& name) { return contract(name).qcs; }

// LOADED carries the checkpoint and one auxiliary asset. CVVDP reports
// its display and revision instead.
inline const char* model_asset(const std::string& name) {
  if (name == "cvvdp") return nullptr;
  if (name == "simplevqa") return "backbone";
  if (name == "hdr-chipqa") return "scaler";
  return "profile";
}

inline bool valid_digest(const std::string& hash, size_t digits = 64) {
  return hash.size() == digits && hash.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// MPS requires an explicit request and cannot silently fall back.
inline bool matches_device(const std::string& requested, const Record& info) {
  const auto& device = info.get("device");
  if (device == "mps") return requested == "mps" && info.get("fallback") == "none";
  if (device == "cuda") return requested == "auto" || requested == "cuda" || requested == "gpu";
  return device == "cpu" && (requested == "auto" || requested == "cpu");
}

inline void check_model(const Record& info, const std::string& metric, const std::string& requested) {
  const auto* asset = model_asset(metric);
  require(matches_device(metric == "hdr-chipqa" ? "cpu" : requested, info), "unexpected learned device");
  require(info.get("fallback").size() <= 80, "invalid fallback reason");
  require(valid_digest(info.get("revision"), 40), "invalid model revision");
  if (asset) require(valid_digest(info.get("checkpoint")) && valid_digest(info.get(asset)), "invalid model identifier");
}

// The method describes the requested source height, independently of the ROI.
inline bool valid_mos(const Record& info, uint64_t height, double estimate) {
  const auto* method = height == 1080 || height == 2160 ? "anchor" :
                       height < 1080 || height > 2160 ? "extrapolated" : "interpolated";
  const auto& version = info.get("mos-version");
  return estimate >= 1 && estimate <= 5 && info.get("mos-method") == method &&
         version != "none" && version.size() <= 96;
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
