#include "metrics_options.h"

#include <algorithm>
#include <stdexcept>
#include "string_utils.h"

namespace metrics {
namespace {

const std::vector<std::string> named = {
    "psnr",
    "ssim",
    "msssim",
    "xpsnr",

    "pu21-psnr",
    "pu21-ssim",
    "pu21-msssim",

    "vmaf",
    "cvvdp",

    "cambi",
    "cvqa-hdr-nr",
    "simplevqa",
    "hdr-chipqa",
};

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

const char* help() {
  return R"(Press M to print frame metrics. The default is 'builtin'.

With PixVQA, press Ctrl+M to measure the buffer or Alt+M to measure
the next 10 seconds. Press the same shortcut again to cancel.

--metrics  Choose one or more names, separated by commas
  builtin   Built-in frame metrics
  auto      PSNR, SSIM, MS-SSIM and VMAF for SDR, PU21 and VMAF for HDR
  pu21      PU21-PSNR, PU21-SSIM and PU21-MS-SSIM for HDR
  nr        No-reference scores (CVQA-HDR-NR and, for SDR, SimpleVQA)
  all       All applicable PixVQA metrics

  Individual metrics
    psnr, ssim, msssim, vmaf, cvvdp (ColorVideoVDP), cvqa-hdr-nr
    pu21-psnr, pu21-ssim, pu21-msssim, cambi (banding, lower is better)
    xpsnr, simplevqa, hdr-chipqa (buffer or timed capture only)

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
)";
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
  return metric == "cambi" || metric == "cvqa-hdr-nr" || metric == "simplevqa" || metric == "hdr-chipqa";
}

const char* Options::nr_sides_name() const {
  return nr_sides == Sides::Left ? "left" : nr_sides == Sides::Right ? "right" : "both";
}

bool Options::requires_sequence() const {
  // All presets include at least one frame metric.
  return external() && std::all_of(selections.begin(), selections.end(), [](const std::string& name) { return name == "xpsnr" || name == "simplevqa" || name == "hdr-chipqa"; });
}

bool Options::frame_nr() const {
  const auto selected = expand(false, false);

  return contains(selected, "cvqa-hdr-nr") || contains(selected, "cambi");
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

      if (selection == "all") {
        add("cvvdp");
        add("cambi");

        if (sequence) {
          add("xpsnr");
          add("hdr-chipqa");
        }
      }
    }

    if (selection == "pu21") {
      add("pu21-psnr");
      add("pu21-ssim");
      add("pu21-msssim");
    } else if (selection == "nr" || selection == "all") {
      add("cvqa-hdr-nr");

      if (sequence && !hdr) {
        add("simplevqa");
      }
    } else if (selection != "auto") {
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
      } else if (contains(named, token) || contains({"auto", "pu21", "nr", "all"}, token)) {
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

      if (metric == "cambi") {
        throw std::logic_error("CAMBI does not support QCS");
      }
      if (metric == "hdr-chipqa") {
        throw std::logic_error("HDR-ChipQA has no per-frame scores for QCS");
      }

      if (!contains(sdr, metric) && !contains(hdr, metric)) {
        throw std::logic_error("--qcs-range requires a selected metric. Check '" + metric + "' with --metrics help.");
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
