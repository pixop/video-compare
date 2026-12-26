#include "hdr_scope_options.h"
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
void require(bool ok, const std::string& message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

template <typename Parse>
void reject(Parse parse, const std::string& name, const std::string& spec, const std::string& reason) {
  try {
    parse(spec);
  } catch (const std::logic_error& error) {
    const std::string what = error.what();
    require(what.find("--" + name + "-options") != std::string::npos && what.find("--hdr") != std::string::npos && what.find(reason) != std::string::npos,
            "Incomplete diagnostic for " + spec + ": " + what);
    return;
  }
  throw std::runtime_error("Accepted invalid " + name + " options: " + spec);
}

void test_options() {
  using namespace hdr_scope;
  const Options defaults;
  require(defaults.histogram.display_mode == DisplayMode::Stack && defaults.waveform.display == DisplayMode::Parade, "HDR layout defaults");
  require(defaults.histogram.max_nits == 10000 && !defaults.histogram.logarithmic && defaults.histogram.graticule, "histogram defaults");
  require(defaults.waveform.max_nits == 10000 && defaults.waveform.intensity == 1 && defaults.waveform.graticule, "waveform defaults");
  const auto& v = defaults.vectorscope;
  require(v.graticule == Graticule::Color && v.targets && v.labels && v.zoom == 1 && v.intensity == 1, "vectorscope defaults");

  const auto hist = parse_histogram("levels_mode=logarithmic:max_nits=100:graticule=none");
  require(hist.logarithmic && !hist.graticule && hist.max_nits == 100, "histogram settings");
  require(!parse_histogram("levels_mode=linear").logarithmic, "linear levels");
  const auto wave = parse_waveform("max_nits=10000:intensity=0:graticule=white");
  require(wave.max_nits == 10000 && wave.intensity == 0 && wave.graticule, "waveform settings");
  require(parse_waveform("intensity=.5").intensity == 0.5F, "decimal intensity");
  const auto vec = parse_vectorscope("zoom=4:labels=0:targets=0:graticule=white:intensity=1.0");
  require(vec.zoom == 4 && !vec.labels && !vec.targets && vec.graticule == Graticule::White && vec.intensity == 1, "vectorscope settings");
  require(parse_vectorscope("graticule=none:zoom=2").zoom == 2, "2x zoom");

  const auto hist_rgb = [](const std::string& spec) { return parse_histogram(spec, ScopeColorMode::Rgb); };
  const auto wave_yuv = [](const std::string& spec) { return parse_waveform(spec, ScopeColorMode::Yuv); };
  require(hist_rgb("components=g").component == 1 && wave_yuv("components=cr").component == 2, "isolated components");
  reject(hist_rgb, "histogram", "components=cb", "r, g or b");
  reject(wave_yuv, "waveform", "components=r", "y, cb or cr");
  reject(wave_yuv, "waveform", "max_nits=400", "signal levels");
  const auto hist_luma = [](const std::string& spec) { return parse_histogram(spec); };
  const auto wave_luma = [](const std::string& spec) { return parse_waveform(spec); };
  reject(hist_luma, "histogram", "components=r", "--scope-color-mode");

  for (const auto& entry : {std::make_pair("stack", DisplayMode::Stack), std::make_pair("parade", DisplayMode::Parade), std::make_pair("overlay", DisplayMode::Overlay)}) {
    const std::string name = entry.first;
    require(hist_rgb("display_mode=" + name + ":components=b").display_mode == entry.second && hist_luma("d=" + name).display_mode == entry.second, "histogram " + name);
    require(wave_yuv("intensity=.5:display=" + name).display == entry.second && wave_luma("d=" + name).display == entry.second, "waveform " + name);
  }
  require(hist_rgb("d=0").display_mode == DisplayMode::Overlay && hist_rgb("display_mode=1").display_mode == DisplayMode::Parade &&
              hist_rgb("d=2").display_mode == DisplayMode::Stack, "FFmpeg histogram display_mode numbers");
  require(wave_yuv("d=0").display == DisplayMode::Overlay && wave_yuv("display=1").display == DisplayMode::Stack &&
              wave_yuv("d=2").display == DisplayMode::Parade, "FFmpeg waveform display numbers");
  reject(hist_luma, "histogram", "display_mode=overlay:d=parade", "duplicate");
  reject(wave_luma, "waveform", "d=1:display=stack", "duplicate");
  reject(hist_rgb, "histogram", "d=3", "stack, parade or overlay");
  reject(wave_yuv, "waveform", "display=stacked", "stack, parade or overlay");
  reject(hist_rgb, "histogram", "display=overlay", "Supported options");
  reject(wave_yuv, "waveform", "display_mode=overlay", "Supported options");
  reject(parse_vectorscope, "vectorscope", "d=stack", "Supported options");

  for (const auto* bad : {"", "zoom", "zoom=", "=2", ":zoom=2", "zoom=2:", "zoom=2::labels=0", "zoom=2=4"}) {
    reject(parse_vectorscope, "vectorscope", bad, "key=value");
  }
  reject(hist_luma, "histogram", "levels_mode=linear:levels_mode=linear", "duplicate");
  reject(hist_luma, "histogram", "levels_mode=log", "logarithmic");
  reject(parse_vectorscope, "vectorscope", "graticule=green", "white");
  reject(parse_vectorscope, "vectorscope", "targets=true", "0 or 1");
  reject(parse_vectorscope, "vectorscope", "labels=2", "0 or 1");
  reject(parse_vectorscope, "vectorscope", "zoom=3", "1, 2 or 4");
  reject(wave_luma, "waveform", "intensity=.5:scale=ire", "scale");
  reject(wave_luma, "waveform", "graticule=color", "white");
  for (const auto* bad : {"-0.1", "1.01", "1.0x", "nan", "Inf", ".", "0..1", "1e-1", " 1", "0x1"}) {
    reject(wave_luma, "waveform", std::string("intensity=") + bad, "0 to 1");
    reject(parse_vectorscope, "vectorscope", std::string("intensity=") + bad, "0 to 1");
  }
  for (const auto* bad : {"0", "99", "10001", "500.0", "100nits", "999999999999999999999999"}) {
    reject(hist_luma, "histogram", std::string("max_nits=") + bad, "100 to 10000");
    reject(wave_luma, "waveform", std::string("max_nits=") + bad, "100 to 10000");
  }
}
}  // namespace

int main() {
  try {
    test_options();
    std::cout << "test_hdr_scope_options: OK\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
}
