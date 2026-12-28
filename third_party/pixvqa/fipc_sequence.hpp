// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// FIPC/3.4 metric contracts and scheduling. Shared by the sender and coordinator.
#pragma once

#include "fipc_frame.hpp"

#include <cmath>

namespace fipc {

using Bounds = std::pair<double, double>;

constexpr uint64_t chipqa_min_frames = 5;

// Public result semantics. READY lists the subset available in this build.
// QCS bounds describe the quality scale, never a validity or clipping range.
struct MetricContract {
  enum Input { Pair, DeferredPair, PairSequence, Side, SideSequence };
  enum Scale { Similarity, Psnr, SignedPsnr, Model, Jod, Banding };
  enum Signal { Source, SampleYuv, TemporalYuv, Display420, DisplayRgb };

  // Independent results follow this order in ACCEPT and at END.
  enum Reply { Scalar, Clamped, Luma, Calibrated, Windowed, Pooled };

  struct SideFields {
    const char* key;
    const char* asset = nullptr;
    uint64_t minimum = 1;
    std::string (*error)(const Picture&) = nullptr;
    const char* experimental_transfer = nullptr;
  };

  // A zero minor means there is no PRELOAD request for this metric.
  struct Preload {
    unsigned minor = 0;
    const char* capability = nullptr;
    const char* device = nullptr;
    bool per_side = false;
  };

  const char* name;
  Input input;
  Scale scale;
  const char* pooling;
  Bounds qcs;
  const char* label;
  Reply reply = Scalar;
  SideFields side = {};
  const char* size_key = "psnr";  // READY minimum for immediate pairs only

  Signal signal = Source;
  Preload preload = {};
  bool frame_estimate = false;
  const char* short_label = nullptr;

  // The current display-light scores need HDR. Spatial windows use SDR.
  bool supports_picture(bool hdr) const { return hdr ? reply != Windowed : reply != Clamped; }
  bool independent() const { return input == Side || input == SideSequence; }
  bool sequence_only() const { return input == PairSequence || input == SideSequence; }
  bool deferred() const { return input == DeferredPair || input == PairSequence; }
  bool interval_samples() const { return reply == Calibrated || reply == Windowed; }
  bool pooled_only(bool windows) const { return reply == Pooled || (reply == Windowed && !windows); }

  // Deferred and windowed traces are delivered in full or withheld.
  // Midpoints already sent survive a failed pool, but cannot form a partial pool.
  bool complete_trace() const { return deferred() || reply == Windowed; }
  bool complete_pool() const { return deferred() || interval_samples(); }

  std::string side_error(const Picture& p) const {
    if (!supports_picture(p.hdr())) return "requires-sdr";
    return side.error ? side.error(p) : std::string{};
  }

  // SCORE supplies the effective transfer for independent luma and
  // calibrated samples. Other scores use the negotiated input domain.
  std::string effective(const Picture& p, const std::string& display = {}) const {
    if (reply == Clamped) return "display-light";
    if (reply == Luma) return cambi_eotf(p);
    if (reply == Calibrated || signal == Display420 || (signal == DisplayRgb && cvvdp_renders_pq(display)))
      return effective_transfer(p);
    return p.transfer;
  }

  const char* unit() const { return scale == Jod ? "JOD" : nullptr; }
  bool has_qcs_range() const { return qcs.first < qcs.second; }
  bool supports_qcs(bool windows) const { return has_qcs_range() && !pooled_only(windows); }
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
  static constexpr M::Preload chip_preload{4, "chipqa-preload", "cpu", true};
  static constexpr M metrics[] = {
      {"psnr",        M::Pair,         M::Psnr,       "mean-mse",            {30, 50},  "PSNR",          M::Scalar, {}, "psnr", M::SampleYuv},
      {"ssim",        M::Pair,         M::Similarity, "mean",                {0.8, 1},  "SSIM",          M::Scalar, {}, "ssim", M::SampleYuv},
      {"msssim",      M::Pair,         M::Similarity, "mean",                {0.8, 1},  "MS-SSIM",       M::Scalar, {}, "msssim", M::SampleYuv},
      {"pu21-psnr",   M::Pair,         M::SignedPsnr, "mean-mse",            {30, 50},  "PU21-PSNR",     M::Clamped},
      {"pu21-ssim",   M::Pair,         M::Similarity, "mean",                {0.8, 1},  "PU21-SSIM",     M::Clamped, {}, "ssim"},
      {"pu21-msssim", M::Pair,         M::Similarity, "mean",                {0.8, 1},  "PU21-MS-SSIM",  M::Clamped, {}, "msssim"},
      {"cvqa-hdr-nr", M::Side,         M::Model,      "calibrated-raw-mean", {0, 10},   "CVQA-HDR-NR",   M::Calibrated,
       {"nr-sides", "profile", 2}, nullptr, M::Source, {2}, true, "CVQA"},
      {"xpsnr",       M::PairSequence, M::SignedPsnr, "pooled-distortion",   {30, 50},  "XPSNR",         M::Scalar, {}, nullptr, M::TemporalYuv},
      {"vmaf",        M::DeferredPair, M::Model,      "mean",                {70, 100}, "VMAF",          M::Scalar, {}, nullptr, M::Display420, {}, true},
      {"cambi",       M::Side,         M::Banding,    "mean",                {},        "CAMBI",         M::Luma, {"cambi-sides", nullptr, 1, cambi_error}},
      {"simplevqa",   M::SideSequence, M::Model,      "mean-fp32",           {1, 5},    "SimpleVQA",     M::Windowed,
       {"simple-sides", "backbone"}, nullptr, M::Source, {4}},
      {"cvvdp",       M::DeferredPair, M::Jod,        "cvvdp-jod",           {0, 10},   "ColorVideoVDP", M::Scalar, {}, nullptr, M::DisplayRgb, {4}},
      {"hdr-chipqa",  M::SideSequence, M::Model,      "sequence-regression", {},        "HDR-ChipQA",    M::Pooled,
       {"chip-sides", "scaler", chipqa_min_frames, chipqa_error, "hlg"}, nullptr, M::Source, chip_preload},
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

inline bool pooled_only(const std::string& name, bool windows) {
  const auto* metric = find_metric(name);
  return metric && metric->pooled_only(windows);
}

inline bool supports_qcs(const std::string& name, bool windows) {
  const auto* metric = find_metric(name);
  return metric && metric->supports_qcs(windows);
}

inline Bounds default_bounds(const std::string& name) { return contract(name).qcs; }

// LOADED carries the checkpoint and one auxiliary asset. CVVDP reports
// its display and revision instead.
inline const char* model_asset(const std::string& name) { return contract(name).side.asset; }

inline const std::string& clamp_status(const Record& reply) {
  const auto& value = reply.get("clamp");
  require(value == "none" || value == "left" || value == "right" || value == "both", "invalid PU21 clamp status");
  return value;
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
  const auto& spec = contract(metric);
  const auto* asset = spec.side.asset;
  require(matches_device(spec.preload.device ? spec.preload.device : requested, info), "unexpected learned device");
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

// Units of the samples field. Windows count complete spatial intervals,
// including on a legacy POOLED reply. Other pooled replies count frames.
struct Sampling {
  uint64_t step, minimum;

  uint64_t count(uint64_t frames) const {
    require(step != 0, "missing sampling interval");
    return frames / step;
  }
};

inline Sampling sampling(const MetricContract& metric, Schedule schedule, SimpleSchedule simple) {
  if (metric.reply == MetricContract::Windowed) return {simple.step, simple.minimum()};
  if (metric.reply == MetricContract::Calibrated) return {schedule.step, metric.side.minimum};
  return {1, metric.side.minimum};
}

}  // namespace fipc
