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

namespace hdr_luminance_histogram {

constexpr int kBinCount = 256;

struct PaneHistogram {
  std::array<uint64_t, kBinCount> bins{};
  uint64_t valid_total{0};
};

struct HistogramData {
  PaneHistogram left;
  PaneHistogram right;
};

// PQ code bins over 0–10,000 nits; upper-bin tie at interior boundaries; black -> bin 0; y >= 10k -> bin 255.
int bin_index_for_display_nits(float nits);

const std::array<float, kBinCount>& bin_min_nits_inclusive();

float percent_of_valid(uint64_t bin_count, uint64_t valid_total);

// Readable shared percent ceiling for both panes (50, 25, 20, 10, 5, 2, 1).
float shared_percent_axis_ceiling(const HistogramData& data);

void accumulate_pane_histogram(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, AVColorTransferCharacteristic trc, PaneHistogram& out,
                               float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

void compute_histogram_data(const AVFrame& left, const AVFrame& right, ConversionFit fit, int left_content_w, int left_content_h, int right_content_w, int right_content_h, int roi_x, int roi_y, int roi_w,
                            int roi_h, HistogramData& out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

bool build_hstack_histogram_bitmap(const HistogramData& data, int pane_width, int pane_height, std::vector<uint8_t>& rgb, hdr_luminance_waveform::HstackLayout& layout_out, std::string& title_suffix_out,
                                   AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc);

std::string build_window_title_suffix(AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc, const HistogramData& data);

// Test/benchmark: per-pixel primaries-aware conversion without row batching.
void accumulate_pane_histogram_scalar_baseline(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, AVColorTransferCharacteristic trc,
                                               PaneHistogram& out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

// Serial row visitor with batched HLG LUT gathers (bin updates stay scalar); equality and before-timing oracle.
void accumulate_pane_histogram_serial_row_scan(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, AVColorTransferCharacteristic trc,
                                               PaneHistogram& out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

// Production scan: serial row visitor or RowWorkers static slices when the ROI is large enough.
void accumulate_pane_histogram_optimized(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, AVColorTransferCharacteristic trc,
                                         PaneHistogram& out, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

// force_row_workers: 0 = default policy, 1 = serial, >=2 = that pool size, ignoring the production size cutoff (tests only; capped at 4).
void accumulate_pane_histogram_with_row_workers(const AVFrame& frame, const hdr_luminance_waveform::WaveformHorizon& horizon, ConversionFit fit, int content_w, int content_h, AVColorTransferCharacteristic trc,
                                                  PaneHistogram& out, int force_row_workers, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

// Marks from the latest scan on this submitting thread. Each dispatched slice writes one byte through the submitter's array. All zeros means the scan did not enter RowWorkers.
const std::array<uint8_t, 4>& last_histogram_dispatch_slots();

// Destroy this thread's reused histogram pool while the thread is still running.
// Joining those workers from a thread_local destructor deadlocks MinGW TLS teardown.
void release_histogram_row_workers();

}  // namespace hdr_luminance_histogram
