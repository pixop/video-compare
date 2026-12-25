#include "hdr_scope_options.h"
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>

namespace hdr_scope {
namespace {

template <typename Apply>
void parse(const std::string& spec, const char* scope, const char* supported, Apply apply) {
  const std::string prefix = std::string("--") + scope + "-options with --hdr: ";
  std::set<std::string> seen;
  size_t start = 0;
  while (true) {
    const auto end = spec.find(':', start);
    const auto pair = spec.substr(start, end - start);
    const auto eq = pair.find('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 == pair.size() || pair.find('=', eq + 1) != std::string::npos) {
      throw std::logic_error(prefix + "expected key=value pairs separated by ':', got '" + pair + "'");
    }
    const auto key = pair.substr(0, eq);
    if (!seen.insert(key).second) {
      throw std::logic_error(prefix + "duplicate option '" + key + "'");
    }
    try {
      if (!apply(key, pair.substr(eq + 1))) {
        throw std::logic_error(prefix + "unsupported option '" + key + "'. Supported options: " + supported);
      }
    } catch (const std::invalid_argument& e) {
      throw std::logic_error(prefix + "invalid '" + pair + "', expected " + e.what());
    }
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
}

int component(const std::string& value, ScopeColorMode mode) {
  if (mode == ScopeColorMode::Luminance) {
    throw std::invalid_argument("components only with --scope-color-mode rgb or yuv");
  }
  const bool rgb = mode == ScopeColorMode::Rgb;
  const char* names[] = {rgb ? "r" : "y", rgb ? "g" : "cb", rgb ? "b" : "cr"};
  for (int i = 0; i < 3; ++i) {
    if (value == names[i]) {
      return i;
    }
  }
  throw std::invalid_argument(rgb ? "r, g or b for rgb" : "y, cb or cr for yuv");
}

int max_nits(const std::string& value, ScopeColorMode mode) {
  if (mode == ScopeColorMode::Yuv) {
    throw std::invalid_argument("max_nits only with luminance or rgb, since yuv uses signal levels");
  }
  if (value.find_first_not_of("0123456789") == std::string::npos && value.size() <= 5) {
    const int n = std::stoi(value);
    if (n >= 100 && n <= kMaxNits) {
      return n;
    }
  }
  throw std::invalid_argument("an integer from 100 to 10000");
}

float intensity(const std::string& value) {
  // Reject non-decimal forms (including NaN/Inf) even in fast-math builds.
  std::istringstream input(value);
  input.imbue(std::locale::classic());
  double n;
  if (value.find_first_not_of("0123456789.") == std::string::npos && (input >> n) && input.eof() && n >= 0.0 && n <= 1.0) {
    return static_cast<float>(n);
  }
  throw std::invalid_argument("a number from 0 to 1");
}

bool flag(const std::string& value) {
  if (value != "0" && value != "1") {
    throw std::invalid_argument("0 or 1");
  }
  return value == "1";
}

bool grid(const std::string& value) {
  if (value != "none" && value != "white") {
    throw std::invalid_argument("none or white");
  }
  return value == "white";
}

}  // namespace

HistogramOptions parse_histogram(const std::string& spec, ScopeColorMode mode) {
  HistogramOptions options;
  parse(spec, "histogram", "levels_mode, max_nits, graticule, components", [&](const std::string& key, const std::string& value) {
    if (key == "levels_mode") {
      if (value != "linear" && value != "logarithmic") {
        throw std::invalid_argument("linear or logarithmic");
      }
      options.logarithmic = value == "logarithmic";
    } else if (key == "max_nits") {
      options.max_nits = max_nits(value, mode);
    } else if (key == "components") {
      options.component = component(value, mode);
    } else if (key == "graticule") {
      options.graticule = grid(value);
    } else {
      return false;
    }
    return true;
  });
  return options;
}

VectorscopeOptions parse_vectorscope(const std::string& spec) {
  VectorscopeOptions options;
  parse(spec, "vectorscope", "graticule, targets, labels, zoom, intensity", [&](const std::string& key, const std::string& value) {
    if (key == "graticule") {
      if (value != "none" && value != "white" && value != "color") {
        throw std::invalid_argument("none, white or color");
      }
      options.graticule = value == "none" ? Graticule::None : value == "white" ? Graticule::White : Graticule::Color;
    } else if (key == "targets") {
      options.targets = flag(value);
    } else if (key == "labels") {
      options.labels = flag(value);
    } else if (key == "zoom") {
      if (value != "1" && value != "2" && value != "4") {
        throw std::invalid_argument("1, 2 or 4");
      }
      options.zoom = std::stoi(value);
    } else if (key == "intensity") {
      options.intensity = intensity(value);
    } else {
      return false;
    }
    return true;
  });
  return options;
}

WaveformOptions parse_waveform(const std::string& spec, ScopeColorMode mode) {
  WaveformOptions options;
  parse(spec, "waveform", "max_nits, intensity, graticule, components", [&](const std::string& key, const std::string& value) {
    if (key == "max_nits") {
      options.max_nits = max_nits(value, mode);
    } else if (key == "components") {
      options.component = component(value, mode);
    } else if (key == "intensity") {
      options.intensity = intensity(value);
    } else if (key == "graticule") {
      options.graticule = grid(value);
    } else {
      return false;
    }
    return true;
  });
  return options;
}

}  // namespace hdr_scope
