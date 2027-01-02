// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// FIPC/3.5 discovery. No metric registry or scoring dependencies.
#pragma once

#include "fipc_frame.hpp"

namespace fipc {

constexpr size_t max_options = 64;
constexpr size_t max_presets = 16;

// Only finite scores are numeric. Perfect matches use the token "inf".
// Finite limits also work in clients compiled with -ffast-math.
constexpr double lowest_score = std::numeric_limits<double>::lowest();
constexpr double highest_score = std::numeric_limits<double>::max();

inline double real(const std::string& text) {
  std::istringstream input(text);
  input.imbue(std::locale::classic());
  double value;
  input >> std::noskipws >> value;
  require(input && input.eof() && text.find_first_not_of("0123456789.+-eE") == std::string::npos, "invalid decimal");
  return value;
}

inline bool contains(const std::vector<std::string>& values, const std::string& item) {
  return std::find(values.begin(), values.end(), item) != values.end();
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

inline std::string display_text(std::string text) {
  std::replace(text.begin(), text.end(), '_', ' ');
  return text;
}

struct Option {
  std::string name, metric, type, initial;
  std::vector<std::string> choices;
  std::string help;

  static bool value_token(const std::string& value) {
    return token(value) && value.size() <= 64 && value.find_first_of(",:") == std::string::npos;
  }

  bool accepts(const std::string& value) const {
    if (!value_token(value)) return false;
    if (type == "choice") return contains(choices, value);
    if (type != "positive") return false;
    try {
      return real(value) > 0;
    } catch (const std::runtime_error&) {
      return false;
    }
  }
};

struct Metric {
  std::string name, label, brief, unit, kind, pooling, delivery, model;
  std::vector<std::string> flags;
  int decimals = 2;
  Bounds qcs{};
  double minimum = lowest_score, maximum = highest_score;

  bool has(const std::string& flag) const { return contains(flags, flag); }
  bool independent() const { return has("side"); }
  bool preload() const { return model == "device" || model == "cpu"; }
  bool supports_qcs() const { return qcs.first < qcs.second; }
  bool accepts(double value) const { return value >= minimum && value <= maximum; }

  static Metric read(const Record& row) {
    row.check("METRIC", {"name", "label", "brief", "unit", "decimals", "kind", "pooling", "delivery",
                         "model", "flags", "lower", "upper", "min", "max"});
    Metric m;
    m.name = row.get("name");
    m.label = row.get("label");
    m.brief = row.get("brief");
    m.unit = row.get("unit") == "none" ? "" : row.get("unit");
    m.decimals = int(row.integer("decimals", 9));
    m.kind = row.get("kind");
    m.pooling = row.get("pooling");
    m.delivery = row.get("delivery");
    m.model = row.get("model");
    m.flags = list(row.get("flags"));
    require(identifier(m.name) && m.label.size() <= 64 && m.brief.size() <= 64 && m.unit.size() <= 16 &&
            identifier(m.kind) && identifier(m.pooling), "invalid metric description");
    for (const auto& flag : m.flags)
      require(contains({"sdr", "hdr", "side", "sequence", "estimate", "perfect", "lower", "raw", "clamp",
                        "mos", "featured", "complete", "unconfigured", "unavailable"}, flag), "unknown metric flag");
    require((m.has("sdr") || m.has("hdr")) &&
            (m.preload() || m.model == "native" || m.model == "none") &&
            (m.delivery == "live" || m.delivery == "deferred" || m.delivery == "pooled"), "invalid metric capabilities");
    if (row.get("min") != "none") m.minimum = real(row.get("min"));
    if (row.get("max") != "none") m.maximum = real(row.get("max"));
    require(m.minimum <= m.maximum && !(m.has("lower") && m.has("perfect")), "invalid score range");
    require(!m.has("mos") || m.independent(), "missing source side for MOS");
    if (row.get("lower") != "none" || row.get("upper") != "none") {
      m.qcs = {real(row.get("lower")), real(row.get("upper"))};
      require(m.supports_qcs(), "invalid QCS range");
    }
    require(m.delivery != "pooled" || (m.has("sequence") && !m.supports_qcs()), "invalid pooled metric");
    return m;
  }
};

struct Preset {
  std::vector<std::string> sdr, hdr;
  std::string help;
};

// A description is finite even if the worker never sends ENDINFO.
// References must follow the corresponding METRIC.
struct Catalog {
  std::map<std::string, Metric> metrics;
  std::map<std::string, Preset> presets;
  std::map<std::string, Option> options;

  bool add(const Record& row) {
    if (row.op == "ENDINFO") {
      row.check("ENDINFO", {});
      require(!metrics.empty(), "empty catalog");
      return false;
    }
    const auto& name = row.get("name");
    require(identifier(name) && name != "none", "invalid name");
    if (row.op == "OPTION") {
      row.check("OPTION", {"name", "metric", "type", "default", "choices", "help"});
      Option opt{name, row.get("metric"), row.get("type"), row.get("default"), {}, row.get("help")};
      if (opt.type == "choice") opt.choices = list(row.get("choices"), Option::value_token);
      else require(row.get("choices") == "none", "unexpected option choices");
      require(options.size() < max_options && metrics.count(opt.metric) && opt.accepts(opt.initial) &&
              opt.help.size() <= 256 && options.emplace(name, std::move(opt)).second,
              "invalid or repeated option");
    } else {
      require(!metrics.count(name) && !presets.count(name), "repeated metric or preset");
      if (row.op == "PRESET") {
        row.check("PRESET", {"name", "sdr", "hdr", "help"});
        require(presets.size() < max_presets && row.get("help").size() <= 256, "invalid preset");
        Preset preset{list(row.get("sdr")), list(row.get("hdr")), row.get("help")};
        for (const auto* members : {&preset.sdr, &preset.hdr})
          for (const auto& member : *members) require(metrics.count(member), "unknown preset member");
        presets.emplace(name, std::move(preset));
      } else {
        require(metrics.size() < max_metrics, "too many metrics");
        metrics.emplace(name, Metric::read(row));
      }
    }
    return true;
  }
};

}  // namespace fipc
