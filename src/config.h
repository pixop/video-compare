#pragma once
#include <string>
#include <vector>
#include "conversion_geometry.h"
#include "core_types.h"
#include "display.h"
#include "hdr_color.h"
#include "hdr_scope_options.h"
#include "metrics_options.h"
#include "scope_color.h"
#include "tone_mapping.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/rational.h>
}

struct TimeShiftConfig {
  AVRational multiplier{1, 1};
  int64_t offset_ms{0};
};

enum class NearestFrameSeeking { Auto, Enabled, Disabled };

enum class ConversionSizeMode { Max, Explicit };

struct ConversionSize {
  ConversionSizeMode mode{ConversionSizeMode::Max};
  int width{0};
  int height{0};
};

struct ScopesConfig {
  bool histogram{false};
  bool vectorscope{false};
  bool waveform{false};

  std::string histogram_options;
  std::string vectorscope_options;
  std::string waveform_options;

  ScopeColorModes sdr_color_modes{};
  hdr_scope::Options hdr;

  bool size_explicit{false};
  int width{1024};  // total scope window width (two panes side-by-side)
  int height{256};  // scope window height
  bool always_on_top{true};
};

struct InputVideo {
  Side side;
  std::string side_description;

  std::string file_name;

  std::string video_filters;
  std::string demuxer;
  std::string decoder;
  std::string hw_accel_spec;

  std::string color_space;
  std::string color_range;
  std::string color_primaries;
  std::string color_trc;

  AVDictionary* demuxer_options{nullptr};   // mutated by Demuxer
  AVDictionary* decoder_options{nullptr};   // mutated by VideoDecoder
  AVDictionary* hw_accel_options{nullptr};  // mutated by VideoDecoder

  ToneMapping tone_mapping_mode{ToneMapping::Auto};
  ToneMapAlgorithm tone_map_algorithm{ToneMapAlgorithm::Clip};
  unsigned peak_luminance_nits{UNSET_PEAK_LUMINANCE};  // [cd / m^2]
  float boost_tone{1};
  hdr_color::InputSettings hdr;
};

struct VideoCompareConfig {
  bool verbose{false};
  bool fit_window_to_usable_bounds{false};
  bool high_dpi_allowed{false};
  float ui_scale{1.0F};
  FontSelection font_selection{};

  bool use_10_bpc{false};
  bool native_hdr{false};  // --hdr input processing and analysis, independent of presentation.
  hdr_output::Options hdr_output;
  float hdr_text_boost{overlay::kDefaultHdrTextBoost};

  bool fast_input_alignment{false};
  bool bilinear_texture_filtering{false};
  bool disable_auto_filters{false};

  bool start_in_subtraction_mode{false};
  bool start_in_fullscreen{false};

  Display::AspectLockMode aspect_lock_mode{Display::AspectLockMode::Off};
  Display::AspectViewMode aspect_view_mode{Display::AspectViewMode::Stretch};
  ConversionSize conversion_size;
  ConversionFit conversion_fit{ConversionFit::Stretch};

  int display_number{0};
  std::tuple<int, int> window_size{-1, -1};

  Display::Mode display_mode{Display::Mode::Split};
  Display::Loop auto_loop_mode{Display::Loop::Off};

  size_t frame_buffer_size{50};

  TimeShiftConfig time_shift;
  NearestFrameSeeking nearest_frame_seeking{NearestFrameSeeking::Auto};

  float wheel_sensitivity{1};

  InputVideo left{LEFT, "Left"};
  std::vector<InputVideo> right_videos;

  ScopesConfig scopes;
  metrics::Options metrics;
};
