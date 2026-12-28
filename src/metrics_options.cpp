#include "metrics_options.h"

#include <algorithm>
#include <stdexcept>
#include "pixvqa/fipc_sequence.hpp"
#include "string_utils.h"

namespace metrics {
namespace {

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

    if (pair.size() != 2) {
      throw std::logic_error(flag + " expects key=value");
    }

    const auto inserted = result.emplace(pair[0], pair[1]);
    if (!inserted.second && inserted.first->second != pair[1]) {
      throw std::logic_error(flag + " has conflicting values for " + pair[0]);
    }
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
    if (seconds <= 0) {
      throw std::logic_error("--metrics-options " + key + " must be positive");
    }

    (key == "duration" ? out.duration : out.cvqa_interval) = seconds;
  } else if (key == "threads" && value.find_first_not_of("0123456789") == std::string::npos && value.size() <= 3 && std::stoi(value) <= 256) {
    out.threads = std::stoi(value);
  } else if (key == "cvvdp-display" && contains({"auto", "standard_fhd", "standard_4k", "standard_hdr_pq", "standard_hdr_hlg"}, value)) {
    out.cvvdp_display = value;
  } else if (key == "vmaf-distance" && contains({"auto", "1.5h", "3h", "5h"}, value)) {
    out.vmaf_distance = value;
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
    throw std::logic_error("Invalid --metrics-options setting '" + key + "=" + value + "'. See --metrics help.");
  }
}

}  // namespace

std::string help() {
  std::vector<std::string> frame, hdr, sequence;

  for (const auto& metric : fipc::metric_contracts()) {
    auto& names = metric.sequence_only() ? sequence : metric.supports_picture(false) ? frame : hdr;
    names.emplace_back(metric.name);
  }

  return string_sprintf(
      R"(Press M to print frame metrics. The default is 'builtin'.

With PixVQA, press Ctrl+M to measure the buffer or Alt+M to measure
the next 10 seconds. Press the same shortcut again to cancel.

--metrics  Choose one or more names, separated by commas
  builtin   Built-in frame metrics
  auto      PSNR, SSIM, MS-SSIM and VMAF for SDR, PU21 and VMAF for HDR
  pu21      PU21-PSNR, PU21-SSIM and PU21-MS-SSIM for HDR
  nr        No-reference scores (CVQA-HDR-NR and, for SDR, SimpleVQA)
  all       All applicable PixVQA metrics

  Individual metrics
    %s
    %s (HDR only)
    %s (buffer or timed capture only)

  cvvdp is ColorVideoVDP. For banding (cambi), lower is better.

--metrics-options  Separate settings with a colon
  duration=10          Seconds to capture
  roi=auto             Visible overlap, full picture for no-reference metrics
                       Use 'visible' or 'full' to override both
  export=off           Save 'csv', 'json' or 'both' in the current directory
  nr-sides=both        Score 'left', 'right' or 'both' without a reference
  cvvdp-display=auto   standard_fhd, standard_4k, standard_hdr_pq or standard_hdr_hlg
  vmaf-distance=auto   Viewing distance in picture heights (1.5h, 3h or 5h)
  cvqa-interval=1      Seconds between samples (two intervals required)
  simplevqa-step=32    One score per 32 frames, or 'native' for original timing
  qcs=on               Set to 'off' to skip quality consistency scores
  device=auto          Select 'cpu', 'cuda' or experimental 'mps' for learned models
  threads=0            CPU threads (0 selects automatically)
  preload=off          Set to 'on' to load models at startup

--qcs-range  Set lower and upper limits, e.g. 'vmaf=70:100,simplevqa=1:5'
--pixvqa     Path to PixVQA if it is outside PATH

VMAF requires 1920x1080 or 3840x2160. Configure learned models in PixVQA.
Use -v for individual samples and model details.

Examples
  video-compare --hdr --metrics vmaf,nr reference.mkv encode.mkv
  video-compare --metrics nr --metrics-options duration=5:export=csv a.mp4 b.mp4
)",
      string_join(frame, ", ").c_str(),
      string_join(hdr, ", ").c_str(),
      string_join(sequence, ", ").c_str());
}

void validate_auto_profile(const std::vector<std::string>& options, const std::string& path) {
  // Keep the source boundary. After merging, a media directory's automatic
  // options file must never choose a program to execute or enable writes.
  const std::string flag = "--metrics-options";

  for (size_t i = 0; i < options.size(); ++i) {
    const auto& token = options[i];

    if (token == flag || token.find(flag + "=") == 0) {
      if (token == flag && i + 1 == options.size()) {
        throw std::logic_error("Missing value for --metrics-options in " + path);
      }

      const auto entries = assignments(flag, token == flag ? options[i + 1] : token.substr(flag.size() + 1), ':');
      const auto format = entries.find("export");

      if (format != entries.end() && format->second != "off") {
        throw std::logic_error("PixVQA export is not allowed in " + path + " when loaded automatically. Use the command line or -o.");
      }
    }

    if (token == "--pixvqa" || token.find("--pixvqa=") == 0) {
      throw std::logic_error("--pixvqa is not allowed in " + path + " when loaded automatically. Use the command line or -o.");
    }
  }
}

bool is_no_reference(const std::string& metric) {
  const auto* contract = fipc::find_metric(metric);
  return contract && contract->independent();
}

const char* Options::nr_sides_name() const {
  return nr_sides == Sides::Left ? "left" : nr_sides == Sides::Right ? "right" : "both";
}

bool Options::requires_sequence() const {
  // All presets include at least one frame metric.
  return external() && std::all_of(selections.begin(), selections.end(), [](const std::string& name) {
           const auto* metric = fipc::find_metric(name);
           return metric && metric->sequence_only();
         });
}

bool Options::frame_nr() const {
  const auto selected = expand(false, false);

  return std::any_of(selected.begin(), selected.end(), [](const std::string& name) {
    const auto& metric = fipc::contract(name);
    return metric.independent() && !metric.sequence_only();
  });
}

bool Options::sequence_nr() const {
  const auto selected = expand(false, true);

  return std::any_of(selected.begin(), selected.end(), is_no_reference);
}

std::vector<std::string> Options::expand(bool hdr, bool sequence) const {
  std::vector<std::string> result;

  const auto add = [&](const std::string& metric) {
    if (!contains(result, metric)) {
      result.push_back(metric);
    }
  };

  for (const auto& selection : selections) {
    if (selection == "all") {
      // Keep frame comparisons first in reports, followed by independent
      // frame scores, sequence metrics and finally interval samples.
      std::vector<std::string> sides, temporal, sampled;

      for (const auto& metric : fipc::metric_contracts()) {
        if (!metric.supports_picture(hdr) || (!sequence && metric.sequence_only())) {
          continue;
        }

        if (metric.interval_samples()) {
          sampled.emplace_back(metric.name);
        } else if (metric.sequence_only()) {
          temporal.emplace_back(metric.name);
        } else if (metric.independent()) {
          sides.emplace_back(metric.name);
        } else {
          add(metric.name);
        }
      }

      for (const auto* group : {&sides, &temporal, &sampled}) {
        for (const auto& name : *group) {
          add(name);
        }
      }

      continue;
    }

    if (selection == "auto" || selection == "pu21") {
      const bool display_light = hdr || selection == "pu21";
      add(display_light ? "pu21-psnr" : "psnr");
      add(display_light ? "pu21-ssim" : "ssim");
      add(display_light ? "pu21-msssim" : "msssim");

      if (selection == "auto") {
        add("vmaf");
      }
    } else if (selection == "nr") {
      add("cvqa-hdr-nr");

      if (sequence && !hdr) {
        add("simplevqa");
      }
    } else {
      add(selection);
    }
  }

  return result;
}

Options parse(const std::vector<std::string>& selections, const std::vector<std::string>& settings, const std::vector<std::string>& ranges, const std::vector<std::string>& executables) {
  Options out;

  for (const auto& path : executables) {
    if (path.empty()) {
      throw std::logic_error("--pixvqa expects an executable path");
    }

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
      } else if (fipc::find_metric(token) || contains({"auto", "pu21", "nr", "all"}, token)) {
        if (!contains(out.selections, token)) {
          out.selections.push_back(token);
        }
      } else {
        throw std::logic_error("Unknown metric '" + token + "'. Use --metrics help to list the choices.");
      }
    }
  }

  for (const auto& text : settings) {
    for (const auto& pair : assignments("--metrics-options", text, ':')) {
      set_option(out, pair.first, pair.second);
    }
  }

  if (out.export_format != Export::Off && !out.external()) {
    throw std::logic_error("--metrics-options export requires PixVQA. Try --metrics auto.");
  }

  if (!ranges.empty() && !out.qcs) {
    throw std::logic_error("--qcs-range conflicts with qcs=off");
  }

  const auto sdr = out.expand(false, true);
  const auto hdr = out.expand(true, true);

  if (out.cvvdp_display != "auto" && !contains(sdr, "cvvdp")) {
    throw std::logic_error("--metrics-options cvvdp-display requires ColorVideoVDP");
  }

  if (out.vmaf_distance != "auto" && !contains(sdr, "vmaf")) {
    throw std::logic_error("--metrics-options vmaf-distance requires VMAF");
  }

  for (const auto& text : ranges) {
    for (const auto& pair : assignments("--qcs-range", text, ',')) {
      const auto& metric = pair.first;

      if (!contains(sdr, metric) && !contains(hdr, metric)) {
        throw std::logic_error("--qcs-range requires a selected metric. Check '" + metric + "' with --metrics help.");
      }

      if (!fipc::supports_qcs(metric, true)) {
        throw std::logic_error("--qcs-range is not available for " + metric);
      }

      const auto bounds = split("--qcs-range", pair.second, ':');

      if (bounds.size() != 2) {
        throw std::logic_error("--qcs-range expects metric=lower:upper");
      }

      const double lower = decimal("--qcs-range", bounds[0]);
      const double upper = decimal("--qcs-range", bounds[1]);

      if (lower >= upper) {
        throw std::logic_error("--qcs-range requires lower < upper");
      }

      out.ranges[metric] = {lower, upper};
    }
  }

  return out;
}

}  // namespace metrics
