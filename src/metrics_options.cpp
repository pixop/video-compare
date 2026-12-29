#include "metrics_options.h"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include "pixvqa/fipc_catalog.hpp"
#include "string_utils.h"

namespace metrics {
namespace {

using fipc::contains;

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
  if (key == "duration") {
    const auto seconds = decimal("--metrics-options " + key, value);
    if (seconds <= 0) {
      throw std::logic_error("--metrics-options " + key + " must be positive");
    }

    out.duration = seconds;
  } else if (key == "threads" && value.find_first_not_of("0123456789") == std::string::npos && value.size() <= 3 && std::stoi(value) <= 256) {
    out.threads = std::stoi(value);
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
  } else if (!contains({"threads", "device", "preload", "qcs", "export", "roi", "nr-sides"}, key) && fipc::identifier(key) && fipc::Option::value_token(value)) {
    out.settings[key] = value;
  } else {
    throw std::logic_error("Invalid --metrics-options setting '" + key + "=" + value + "'. See --metrics help.");
  }
}

}  // namespace

std::string help(const fipc::Catalog* catalog) {
  std::ostringstream out;

  out << R"(Press M to print frame metrics. The default is 'builtin'.

With PixVQA, press Ctrl+M to measure the buffer or Alt+M to measure
the next 10 seconds. Press the same shortcut again to cancel.

--metrics  Choose one or more names, separated by commas
  builtin    Built-in frame metrics
)";

  if (catalog) {
    for (const auto& entry : catalog->presets) {
      out << "  " << std::left << std::setw(10) << entry.first << " " << fipc::display_text(entry.second.help) << "\n";
    }

    out << "\n  Individual metrics\n";

    for (const auto& entry : catalog->metrics) {
      const auto& m = entry.second;

      out << "    " << std::left << std::setw(16) << m.name << " " << m.label;

      if (m.independent()) {
        out << ", no reference";
      }

      if (m.has("sequence")) {
        out << ", buffer or capture";
      }

      if (!m.has("hdr") || !m.has("sdr")) {
        out << (m.has("hdr") ? ", HDR only" : ", SDR only");
      }

      if (m.has("lower")) {
        out << ", lower is better";
      }

      if (m.has("unavailable") || m.has("unconfigured")) {
        out << (m.has("unavailable") ? " (unavailable)" : " (not configured)");
      }

      out << "\n";
    }
  } else {
    out << "  auto      Use PixVQA for the current inputs\n\n"
        << "Install PixVQA or add --pixvqa PATH to list its metrics and options.\n";
  }

  out << R"(
--metrics-options  Separate settings with a colon
  duration=10          Seconds to capture
  roi=auto             Visible overlap, full picture for no-reference metrics
                       Use 'visible' or 'full' to override both
  export=off           Save 'csv', 'json' or 'both' in the current directory
  nr-sides=both        Score 'left', 'right' or 'both' without a reference
  qcs=on               Set to 'off' to skip quality consistency scores
  device=auto          Select 'cpu', 'cuda' or experimental 'mps' for learned models
  threads=0            CPU threads (0 selects automatically)
  preload=off          Set to 'on' to load models at startup
)";

  if (catalog) {
    for (const auto& entry : catalog->options) {
      const auto& opt = entry.second;
      out << "  " << std::left << std::setw(20) << opt.name + "=" + opt.initial << " " << fipc::display_text(opt.help);

      if (opt.type == "choice") {
        out << " (" << string_join(opt.choices, ", ") << ")";
      }

      out << "\n";
    }
  }

  out << R"(
--qcs-range  Set limits as metric=lower:upper, separated by commas
--pixvqa     Path to PixVQA if it is outside PATH

Use -v for individual samples and model details.

Example
  video-compare --hdr --metrics auto --metrics-options duration=5:export=csv a.mkv b.mkv
)";

  return out.str();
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

const char* Options::nr_sides_name() const {
  return nr_sides == Sides::Left ? "left" : nr_sides == Sides::Right ? "right" : "both";
}

std::vector<std::string> Options::expand(const fipc::Catalog& catalog, bool hdr, bool sequence) const {
  std::vector<std::string> names;

  const auto add = [&](const std::string& name) {
    if (!contains(names, name)) {
      names.push_back(name);
    }
  };

  for (const auto& name : selections) {
    const auto preset = catalog.presets.find(name);

    if (preset != catalog.presets.end()) {
      for (const auto& member : hdr ? preset->second.hdr : preset->second.sdr) {
        if (sequence || !catalog.metrics.at(member).has("sequence")) {
          add(member);
        }
      }
    } else if (catalog.metrics.count(name)) {
      add(name);
    } else {
      throw std::logic_error("Unknown metric '" + name + "'. See --metrics help.");
    }
  }

  // Keep explicit sequence metrics in mixed requests so the worker
  // can explain each omission. A sequence-only selection needs a shortcut hint.
  if (!sequence && std::none_of(names.begin(), names.end(), [&](const std::string& name) { return !catalog.metrics.at(name).has("sequence"); })) {
    names.clear();
  }

  return names;
}

void Options::validate(const fipc::Catalog& catalog) const {
  const auto sdr = expand(catalog, false, true);
  const auto hdr = expand(catalog, true, true);

  const auto selected = [&](const std::string& name) { return contains(sdr, name) || contains(hdr, name); };

  for (const auto& setting : settings) {
    const auto option = catalog.options.find(setting.first);

    if (option == catalog.options.end() || !option->second.accepts(setting.second)) {
      throw std::logic_error("Invalid --metrics-options setting '" + setting.first + "=" + setting.second + "'. See --metrics help.");
    }

    if (!selected(option->second.metric)) {
      throw std::logic_error("--metrics-options " + setting.first + " requires " + catalog.metrics.at(option->second.metric).label);
    }
  }

  for (const auto& range : ranges) {
    if (!selected(range.first)) {
      throw std::logic_error("--qcs-range requires a selected metric. Check '" + range.first + "' with --metrics help.");
    }

    if (!catalog.metrics.at(range.first).supports_qcs()) {
      throw std::logic_error("--qcs-range is not available for " + range.first);
    }
  }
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
      } else if (fipc::identifier(token)) {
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

  if ((!out.settings.empty() || !ranges.empty()) && !out.external()) {
    throw std::logic_error("Metric settings and QCS ranges require PixVQA. Try --metrics auto.");
  }

  for (const auto& text : ranges) {
    for (const auto& pair : assignments("--qcs-range", text, ',')) {
      const auto& metric = pair.first;

      if (!fipc::identifier(metric)) {
        throw std::logic_error("Invalid --qcs-range metric '" + metric + "'");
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

  if (out.settings.size() > fipc::max_options || out.ranges.size() > fipc::max_metrics || out.selections.size() > fipc::max_metrics + fipc::max_presets) {
    throw std::logic_error("Too many metrics or settings");
  }

  return out;
}

}  // namespace metrics
