#include "metrics_options.h"

#include <algorithm>
#include <stdexcept>
#include "string_utils.h"

namespace metrics {
namespace {

const std::vector<std::string> named = {"psnr", "ssim", "msssim", "xpsnr", "pu21-psnr", "pu21-ssim", "pu21-msssim", "vmaf", "cvqa-hdr-nr", "simplevqa"};

bool contains(const std::vector<std::string>& names, const std::string& value) {
  return std::find(names.begin(), names.end(), value) != names.end();
}

std::vector<std::string> split(const std::string& flag, const std::string& text, char delimiter) {
  auto parts = string_split(text, delimiter);
  if (text.empty() || text.back() == delimiter || contains(parts, "")) {
    throw std::logic_error(flag + " contains an empty value");
  }
  return parts;
}

std::map<std::string, std::string> assignments(const std::string& flag, const std::string& text, char delimiter) {
  std::map<std::string, std::string> result;
  for (const auto& entry : split(flag, text, delimiter)) {
    const auto pair = split(flag, entry, '=');
    if (pair.size() != 2) throw std::logic_error(flag + " expects key=value");
    const auto inserted = result.emplace(pair[0], pair[1]);
    if (!inserted.second && inserted.first->second != pair[1]) throw std::logic_error(flag + " has conflicting values for " + pair[0]);
  }
  return result;
}

double decimal(const std::string& flag, const std::string& value) {
  try {
    return parse_strict_double(value);
  } catch (const std::invalid_argument&) {
    throw std::logic_error(flag + " expects a finite number, got " + value);
  }
}

void set_option(Options& out, const std::string& key, const std::string& value) {
  if (key == "duration" || key == "cvqa-interval") {
    const auto seconds = decimal("--metrics-options " + key, value);
    if (seconds <= 0) throw std::logic_error("--metrics-options " + key + " must be positive");
    (key == "duration" ? out.duration : out.cvqa_interval) = seconds;
  } else if (key == "threads" && value.find_first_not_of("0123456789") == std::string::npos && value.size() <= 3 && std::stoi(value) <= 256) {
    out.threads = std::stoi(value);
  } else if (key == "simplevqa-step" && (value == "32" || value == "native")) {
    out.simple_step = value;
  } else if (key == "device" && contains({"auto", "cpu", "gpu", "cuda", "mps"}, value)) {
    out.device = value;
  } else if ((key == "qcs" || key == "preload") && (value == "on" || value == "off")) {
    (key == "qcs" ? out.qcs : out.preload) = value == "on";
  } else if (key == "export" && contains({"off", "csv", "json", "both"}, value)) {
    out.export_format = value == "csv" ? Export::Csv : value == "json" ? Export::Json : value == "both" ? Export::Both : Export::Off;
  } else if (key == "roi" && contains({"auto", "visible", "full"}, value)) {
    out.roi = value == "auto" ? Region::Auto : value == "visible" ? Region::Visible : Region::Full;
  } else if (key == "nr-sides" && contains({"both", "left", "right"}, value)) {
    out.nr_sides = value == "both" ? Sides::Both : value == "left" ? Sides::Left : Sides::Right;
  } else {
    throw std::logic_error("--metrics-options invalid setting " + key + "=" + value);
  }
}

}  // namespace

bool enables_export(const std::string& settings) {
  const auto entries = assignments("--metrics-options", settings, ':');
  const auto it = entries.find("export");
  return it != entries.end() && it->second != "off";
}

bool Options::frame_nr() const {
  return contains(expand(false, false), "cvqa-hdr-nr");
}

bool Options::sequence_nr() const {
  const auto selected = expand(false, true);
  return contains(selected, "simplevqa") || contains(selected, "cvqa-hdr-nr");
}

std::vector<std::string> Options::expand(bool hdr, bool sequence) const {
  std::vector<std::string> result;
  const auto add = [&](const std::string& metric) {
    if (!contains(result, metric)) result.push_back(metric);
  };
  for (const auto& selection : selections) {
    if (selection == "auto" || selection == "all") {
      if (!hdr || selection == "all") {
        add("psnr");
        add("ssim");
        add("msssim");
      }
      if (hdr) {
        add("pu21-psnr");
        add("pu21-ssim");
        add("pu21-msssim");
      }
      add("vmaf");
      if (selection == "all" && sequence) add("xpsnr");
    }
    if (selection == "pu21") {
      add("pu21-psnr");
      add("pu21-ssim");
      add("pu21-msssim");
    } else if (selection == "nr" || selection == "all") {
      add("cvqa-hdr-nr");
      if (sequence && !hdr) add("simplevqa");
    } else if (selection != "auto") {
      add(selection);
    }
  }
  return result;
}

Options parse(const std::vector<std::string>& selections, const std::vector<std::string>& settings,
              const std::vector<std::string>& ranges, const std::vector<std::string>& executables) {
  Options out;
  for (const auto& path : executables) {
    if (path.empty()) throw std::logic_error("--pixvqa expects an executable path");
    out.executable = path;
  }
  if (selections.empty() && !out.executable.empty()) {
    out.builtin = false;
    out.selections = {"auto"};
  }
  for (const auto& list : selections) {
    out.builtin = false;
    out.selections.clear();
    for (const auto& token : split("--metrics", list, ',')) {
      if (token == "builtin") {
        out.builtin = true;
      } else if (contains(named, token) || contains({"auto", "pu21", "nr", "all"}, token)) {
        if (!contains(out.selections, token)) out.selections.push_back(token);
      } else {
        throw std::logic_error("--metrics unknown metric or preset " + token);
      }
    }
  }
  for (const auto& text : settings) {
    for (const auto& pair : assignments("--metrics-options", text, ':')) set_option(out, pair.first, pair.second);
  }
  if (out.export_format != Export::Off && !out.external()) {
    throw std::logic_error("--metrics-options export requires a PixVQA metric. Select --metrics auto or another external metric.");
  }
  if (!ranges.empty() && !out.qcs) throw std::logic_error("--qcs-range conflicts with qcs=off");
  const auto sdr = out.expand(false, true);
  const auto hdr = out.expand(true, true);
  for (const auto& text : ranges) {
    for (const auto& pair : assignments("--qcs-range", text, ',')) {
      const auto& metric = pair.first;
      if (!contains(sdr, metric) && !contains(hdr, metric)) {
        throw std::logic_error("--qcs-range requires a selected, QCS-eligible metric, got " + metric);
      }
      const auto bounds = split("--qcs-range", pair.second, ':');
      if (bounds.size() != 2) throw std::logic_error("--qcs-range expects metric=lower:upper");
      const double lower = decimal("--qcs-range", bounds[0]);
      const double upper = decimal("--qcs-range", bounds[1]);
      if (lower >= upper) throw std::logic_error("--qcs-range requires lower < upper");
      out.ranges[metric] = {lower, upper};
    }
  }
  return out;
}

}  // namespace metrics
