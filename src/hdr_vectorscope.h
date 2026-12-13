#pragma once

#include "conversion_geometry.h"
#include "hdr_luminance_waveform.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

namespace hdr_vectorscope {

constexpr int kAxisBins = 257;
constexpr int kBinCount = kAxisBins * kAxisBins;

enum class PaneAvailability { Supported, Unsupported, EmptyIntersection };

struct PaneVectorscope {
  std::vector<uint64_t> bins;
  uint64_t valid_total{0};
  PaneAvailability availability{PaneAvailability::Unsupported};
  std::string unavailable_reason;

  PaneVectorscope() = default;

  bool bins_allocated() const { return bins.size() == static_cast<size_t>(kBinCount); }
  void ensure_bins();
  void clear_bins();
};

struct VectorscopeData {
  PaneVectorscope left;
  PaneVectorscope right;
};

struct GridCoord {
  int cb{0};
  int cr{0};
};

struct ReferenceMarker {
  int cb{0};
  int cr{0};
  const char* label{nullptr};
};

// BT.2100-3 Table 6 on nonlinear R′G′B′ / 65535; no transfer-function decode.
GridCoord project_rgb48_table6(uint16_t r, uint16_t g, uint16_t b);
int bin_index_from_grid(int cb, int cr);

// Contiguous span on one RGB48 row; outputs bin indices (projection only, no scatter).
int project_rgb48_span_to_bin_indices(const uint16_t* row, int x0, int count, uint32_t* out_bins);

// SoA Table 6 projection used by the accumulation hot path (tests may compare to an independent oracle).
void project_rgb48_batch_table6(const uint16_t* rs, const uint16_t* gs, const uint16_t* bs, int count, uint32_t* out_bins);

bool pane_vectorscope_eligible(const AVFrame& frame);

// HDR reference targets and PQ58/HLG75 legend render only for supported native HDR panes.
inline bool pane_renders_reference_overlay(const PaneVectorscope& pane) {
  return pane.availability == PaneAvailability::Supported;
}
std::string unsupported_pane_reason(const AVFrame& frame);

uint64_t pane_density_peak(const PaneVectorscope& pane);
uint64_t shared_density_peak(const VectorscopeData& data);

// Square plot bitmap extent that fits between measured header/footer chrome (matches F2 SDL presentation).
int plot_bitmap_side_for_pane(int drawable_w, int drawable_h, float header_h, float footer_h);

std::array<ReferenceMarker, 6> reference_markers_for_transfer(AVColorTransferCharacteristic trc);

void accumulate_pane_vectorscope_scalar_baseline(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out);

void accumulate_pane_vectorscope_serial_row_scan(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out);

void accumulate_pane_vectorscope_optimized(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out);

// force_row_workers: 0 = default policy, 1 = serial, >=2 = that pool size (tests only; capped at 4).
void accumulate_pane_vectorscope_with_row_workers(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                                  int force_row_workers);

const std::array<uint8_t, 4>& last_vectorscope_dispatch_slots();

void release_vectorscope_row_workers();

void accumulate_pane_vectorscope(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out);

void compute_vectorscope_data(const AVFrame& left, const AVFrame& right, ConversionFit fit, int left_content_w, int left_content_h, int right_content_w, int right_content_h, int roi_x, int roi_y,
                              int roi_w, int roi_h, VectorscopeData& out);

std::string build_window_title_suffix(AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc, const VectorscopeData& data);

bool build_hstack_vectorscope_bitmap(const VectorscopeData& data, int pane_width, int pane_height, std::vector<uint8_t>& rgb, hdr_luminance_waveform::HstackLayout& layout_out,
                                     std::string& title_suffix_out, AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc);

// Plot geometry for a pane bitmap (square trace area within pane_width x pane_height).
struct PanePlotGeometry {
  int plot_x{0};
  int plot_y{0};
  int plot_w{0};
  int plot_h{0};
};

PanePlotGeometry pane_plot_geometry(int pane_width, int pane_height);

int grid_cr_to_plot_y(int cr, int plot_y, int plot_h);

}  // namespace hdr_vectorscope