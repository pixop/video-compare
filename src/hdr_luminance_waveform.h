#pragma once

#include "conversion_geometry.h"
#include "hdr_color.h"
#include "hdr_scope_options.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

namespace hdr_luminance_waveform {

constexpr float kFixedAxisMaxNits = hdr_scope::kMaxNits;

// BT.2020 photometric Y in nits (PQ EOTF or HLG inverse OETF+OOTF @ 1000 nits peak).
float absolute_y_nits_from_rgb48(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

struct WaveformHorizon {
  int x{0};
  int y{0};
  int w{0};
  int h{0};
  bool valid{false};
};

// ROI clipped to frame; shared horizontal domain for both panes.
WaveformHorizon shared_waveform_horizon(int frame_w, int frame_h, int roi_x, int roi_y, int roi_w, int roi_h);

bool is_sampleable_canvas_pixel(ConversionFit fit, int frame_w, int frame_h, int content_w, int content_h, int canvas_x, int canvas_y);

// Map canvas X to plot column index [0, plot_w).
int canvas_x_to_plot_column(int canvas_x, const WaveformHorizon& horizon, int plot_w);

// Vertical plot row for decoded nits on the selected PQ-spaced axis.
int pq_spaced_plot_y(float nits, int plot_y, int plot_h, int max_nits = hdr_scope::kMaxNits);

constexpr int kNoPeak = -1;
constexpr int kPeakAboveRange = -2;

struct PaneStats {
  float peak_nits{0.0F};
  bool has_samples{false};
  std::vector<int> peak_rows;  // Preserve single-column peaks when the view is scaled down.
  int distribution_row_stride{1};
};

struct AxisTick {
  float nits;
  const char* label;
};

// Endpoints and the most useful reference levels get first choice of label space.
constexpr std::array<AxisTick, 9> kAxisTicks{{
    {0.0F, "0"}, {100.0F, "100"}, {203.0F, "203"}, {1000.0F, "1,000"}, {10.0F, "10"},
    {1.0F, "1"}, {0.1F, "0.1"}, {400.0F, "400"}, {4000.0F, "4,000"},
}};

inline bool reference_tick(float nits) { return nits == 100.0F || nits == 203.0F || nits == 1000.0F; }

struct PanePlotParams {
  int plot_x{0};
  int plot_y{0};
  int plot_w{0};
  int plot_h{0};
};

void raster_waveform_pane(const AVFrame& frame, const WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, int pane_width, int pane_height, AVColorTransferCharacteristic trc,
                          std::vector<uint8_t>& rgb, PanePlotParams& params_out, PaneStats& stats_out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits, const hdr_scope::WaveformOptions& options = {});

std::string build_window_title_suffix(AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc, const PaneStats& left_stats, const PaneStats& right_stats, int max_nits = hdr_scope::kMaxNits);

// PQ-spaced plot row with exact fallback at bucket boundaries (tests).
int pq_spaced_plot_row_lookup(float nits, int plot_y, int plot_h, int max_nits = hdr_scope::kMaxNits);

// LUT max |error| vs exact at graticule ticks (tests).
int pq_plot_y_lut_max_graticule_error(int plot_y, int plot_h);

struct HstackLayout {
  int out_width{0};
  int out_height{0};
  int left_pane_x{0};
  int right_pane_x{0};
  int pane_width{0};
  int pane_height{0};
};

HstackLayout hstack_layout(int pane_width, int pane_height);

bool build_hstack_waveform_bitmap(const AVFrame& left, const AVFrame& right, ConversionFit fit, int left_content_w, int left_content_h, int right_content_w, int right_content_h, int roi_x, int roi_y,
                                  int roi_w, int roi_h, int pane_width, int pane_height, std::vector<uint8_t>& rgb, HstackLayout& layout_out, std::string& title_suffix_out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits,
                                  const hdr_scope::WaveformOptions& options = {}, std::array<PaneStats, 2>* stats_out = nullptr);

// Exposed for unit tests (PQ-spaced Y from nits).
int nits_to_pq_spaced_plot_y(float nits, const PanePlotParams& pane);

// Destroy this thread's reused waveform pool while the thread is still running.
// The scope worker owns the same thread_local RowWorkers pattern as the histogram.
void release_waveform_row_workers();

}  // namespace hdr_luminance_waveform
