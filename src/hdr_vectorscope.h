#pragma once

#include "conversion_geometry.h"
#include "hdr_color.h"
#include "hdr_vectorscope_color.h"
#include "hdr_luminance_waveform.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

namespace hdr_vectorscope {

constexpr size_t kDensityBinCount = static_cast<size_t>(hdr_vectorscope_color::kGridSize) * static_cast<size_t>(hdr_vectorscope_color::kGridSize);

enum class PaneMode {
  NativePq,
  NativeHlg,
  SdrToPq,
  Unavailable,
};

struct PaneVectorscope {
  std::vector<uint64_t> bins;
  uint64_t valid_total{0};
  PaneMode mode{PaneMode::Unavailable};
  std::string unavailable_reason;
  std::string pane_label;
  AVColorTransferCharacteristic frame_trc{AVCOL_TRC_UNSPECIFIED};
  AVColorPrimaries frame_primaries{AVCOL_PRI_UNSPECIFIED};

  void clear_bins();
};

struct VectorscopeData {
  PaneVectorscope left;
  PaneVectorscope right;
  uint64_t shared_peak_count{0};
};

PaneMode classify_pane_mode(const AVFrame& frame, std::string& unavailable_reason_out, std::string& pane_label_out);

int bin_index_for_cb_cr(int cb_idx, int cr_idx);

void accumulate_pane_vectorscope_scalar_baseline(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                                 float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

void accumulate_pane_vectorscope_serial_row_scan(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                                 float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

void accumulate_pane_vectorscope_optimized(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                           float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

void accumulate_pane_vectorscope_with_row_workers(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, PaneVectorscope& out,
                                                  int force_row_workers, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

const std::array<uint8_t, 4>& last_vectorscope_dispatch_slots();

void release_vectorscope_row_workers();

void compute_vectorscope_data(const AVFrame& left, const AVFrame& right, ConversionFit fit, int left_content_w, int left_content_h, int right_content_w, int right_content_h, int roi_x, int roi_y,
                              int roi_w, int roi_h, VectorscopeData& out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

uint64_t shared_density_peak(const VectorscopeData& data);

bool build_hstack_vectorscope_bitmap(const VectorscopeData& data, int pane_width, int pane_height, std::vector<uint8_t>& rgb, hdr_luminance_waveform::HstackLayout& layout_out,
                                     std::string& title_suffix_out);

std::string build_window_title_suffix(const VectorscopeData& data);

bool vectorscope_data_equal(const VectorscopeData& a, const VectorscopeData& b);

}  // namespace hdr_vectorscope