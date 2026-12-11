#pragma once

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
  std::string title_suffix;
};

struct NativeHdrScopeCompleted {
  NativeHdrWaveformResult waveform;
  NativeHdrHistogramResult histogram;
};

bool rasterize_native_hdr_waveform(const NativeHdrWaveformJob& job, NativeHdrWaveformResult& out);
bool rasterize_native_hdr_histogram(const NativeHdrWaveformJob& job, NativeHdrHistogramResult& out);
void compute_native_hdr_scope_job(const NativeHdrWaveformJob& job, NativeHdrScopeCompleted& out);

}  // namespace hdr_scope_job