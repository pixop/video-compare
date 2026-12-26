#pragma once

#include "scope_color.h"
#include <string>

namespace hdr_scope {

constexpr int kMaxNits = 10000;
enum class Graticule { None, White, Color };
enum class DisplayMode { Stack, Parade, Overlay };

// -1 selects all components of the chosen mode. Otherwise the index is
// R/G/B or Y′/Cb/Cr respectively.
constexpr int kAllComponents = -1;

struct HistogramOptions {
  int max_nits{kMaxNits};
  bool logarithmic{false};
  bool graticule{true};
  int component{kAllComponents};
  DisplayMode display_mode{DisplayMode::Stack};
};

struct VectorscopeOptions {
  Graticule graticule{Graticule::Color};
  bool targets{true};
  bool labels{true};
  int zoom{1};
  float intensity{1.0F};
};

struct WaveformOptions {
  int max_nits{kMaxNits};
  float intensity{1.0F};
  bool graticule{true};
  int component{kAllComponents};
  DisplayMode display{DisplayMode::Parade};
};

struct Options {
  ScopeColorModes color_modes = scope_color_defaults(true);
  HistogramOptions histogram;
  VectorscopeOptions vectorscope;
  WaveformOptions waveform;
};

HistogramOptions parse_histogram(const std::string& spec, ScopeColorMode mode = ScopeColorMode::Luminance);
VectorscopeOptions parse_vectorscope(const std::string& spec);
WaveformOptions parse_waveform(const std::string& spec, ScopeColorMode mode = ScopeColorMode::Luminance);

}  // namespace hdr_scope
