#pragma once

#include <string>

namespace hdr_scope {

constexpr int kMaxNits = 10000;
enum class Graticule { None, White, Color };

struct HistogramOptions {
  int max_nits{kMaxNits};
  bool logarithmic{false};
  bool graticule{true};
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
};

struct Options {
  HistogramOptions histogram;
  VectorscopeOptions vectorscope;
  WaveformOptions waveform;
};

HistogramOptions parse_histogram(const std::string& spec);
VectorscopeOptions parse_vectorscope(const std::string& spec);
WaveformOptions parse_waveform(const std::string& spec);

}  // namespace hdr_scope
