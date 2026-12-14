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

constexpr int kGridSize = 257;
constexpr float kAxisMin = -0.5F;
constexpr float kAxisMax = 0.5F;
constexpr int kNeutralBin = 128;
constexpr float kCbScale = 1.8814F;
constexpr float kCrScale = 1.4746F;

enum class PanePlotTransfer {
  NativePq,
  NativeHlg,
  SdrDerivedPq,
};

enum class PaneStatus {
  Ok,
  Unavailable,
};

struct PaneVectorscope {
  // Keep the density grid off the stack, including in reusable worker scratch.
  std::vector<uint64_t> bins = std::vector<uint64_t>(kGridSize * kGridSize);
  uint64_t valid_total{0};
  PaneStatus status{PaneStatus::Unavailable};
  PanePlotTransfer plot_transfer{PanePlotTransfer::NativePq};
  AVColorTransferCharacteristic source_trc{AVCOL_TRC_UNSPECIFIED};
  AVColorPrimaries source_primaries{AVCOL_PRI_UNSPECIFIED};
  std::string unavailable_reason;
  std::string pane_label;
};

struct VectorscopeData {
  PaneVectorscope left;
  PaneVectorscope right;
};

// BT.2100 Table 6 non-constant-luminance Cb/Cr from full-range nonlinear BT.2020 R′G′B′ (0–1).
void bt2020_rgb_unit_to_cb_cr(float r_unit, float g_unit, float b_unit, float& cb_out, float& cr_out);

// Quantize one axis (−0.5…+0.5 inclusive) to bin 0…256. Tie: std::lround (half away from zero), then clamp.
int quantize_cb_cr_axis_to_bin(float axis_value);

// Flat bin index: cb_bin + cr_bin * kGridSize (display inverts Cr only when rasterizing).
int cb_cr_bins_to_flat_index(int cb_bin, int cr_bin);

int flat_index_from_rgb48(uint16_t r, uint16_t g, uint16_t b);


struct Bt2111BarTarget {
  const char* name;
  uint16_t r;
  uint16_t g;
  uint16_t b;
  float cb;
  float cr;
};

// ITU-R BT.2111-2 main BT.2020 bars: PQ 58% full range (Table 4) and HLG 75% narrow range (Table 2).
const std::array<Bt2111BarTarget, 6>& bt2111_chromatic_bar_targets_pq();
const std::array<Bt2111BarTarget, 6>& bt2111_chromatic_bar_targets_hlg();

uint64_t shared_density_scale_max(const VectorscopeData& data);

void qualify_pane(const AVFrame& frame, PaneVectorscope& pane_out);

void accumulate_pane_vectorscope_scalar_baseline(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                                 float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

void accumulate_pane_vectorscope_optimized(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                           float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

// force_row_workers: 0 = default policy, 1 = serial, >=2 = that pool size (tests only; capped at 4).
void accumulate_pane_vectorscope_with_row_workers(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                                  int force_row_workers, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

const std::array<uint8_t, 4>& last_vectorscope_dispatch_slots();

void release_vectorscope_row_workers();

void compute_vectorscope_data(const AVFrame& left, const AVFrame& right, ConversionFit fit, int left_content_w, int left_content_h, int right_content_w, int right_content_h, int roi_x, int roi_y,
                              int roi_w, int roi_h, VectorscopeData& out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

bool build_hstack_vectorscope_bitmap(const VectorscopeData& data, int pane_width, int pane_height, std::vector<uint8_t>& rgb, hdr_luminance_waveform::HstackLayout& layout_out,
                                     std::string& title_suffix_out);

std::string build_window_title_suffix(const VectorscopeData& data);

}  // namespace hdr_vectorscope