#pragma once

#include "hdr_luminance_histogram.h"
#include "hdr_vectorscope.h"
#include "hdr_scope_job.h"
#include <cstdint>
#include <string>
#include <vector>

namespace hdr_scope_job {

struct NativeHdrWaveformResult {
  bool ok{false};
  uint64_t epoch{0};
  uint64_t submit_seq{0};
  int64_t completed_at_us{0};
  std::string left_key;
  std::string right_key;
  std::vector<uint8_t> rgb;
  int width{0};
  int height{0};
  std::string title_suffix;
};

struct NativeHdrHistogramResult {
  bool ok{false};
  uint64_t epoch{0};
  uint64_t submit_seq{0};
  int64_t completed_at_us{0};
  std::string left_key;
  std::string right_key;
  std::vector<uint8_t> rgb;
  int width{0};
  int height{0};
  float percent_axis_ceiling{100.0F};
  hdr_luminance_histogram::HistogramData histogram_data{};
  bool histogram_data_valid{false};
  AVColorTransferCharacteristic left_trc{AVCOL_TRC_UNSPECIFIED};
  AVColorTransferCharacteristic right_trc{AVCOL_TRC_UNSPECIFIED};
  std::string title_suffix;
};

struct NativeHdrVectorscopeResult {
  bool ok{false};
  uint64_t epoch{0};
  uint64_t submit_seq{0};
  int64_t completed_at_us{0};
  std::string left_key;
  std::string right_key;
  int width{0};
  int height{0};
  hdr_vectorscope::VectorscopeData vectorscope_data{};
  bool vectorscope_data_valid{false};
  AVColorTransferCharacteristic left_trc{AVCOL_TRC_UNSPECIFIED};
  AVColorTransferCharacteristic right_trc{AVCOL_TRC_UNSPECIFIED};
  std::string title_suffix;
};

struct NativeHdrScopeCompleted {
  NativeHdrWaveformResult waveform;
  NativeHdrHistogramResult histogram;
  NativeHdrVectorscopeResult vectorscope;
};

bool rasterize_native_hdr_waveform(const NativeHdrWaveformJob& job, NativeHdrWaveformResult& out);
bool rasterize_native_hdr_histogram(const NativeHdrWaveformJob& job, NativeHdrHistogramResult& out);
bool rasterize_native_hdr_vectorscope(const NativeHdrWaveformJob& job, NativeHdrVectorscopeResult& out);
void compute_native_hdr_scope_job(const NativeHdrWaveformJob& job, NativeHdrScopeCompleted& out);

}  // namespace hdr_scope_job