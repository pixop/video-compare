#pragma once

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

bool rasterize_native_hdr_waveform(const struct NativeHdrWaveformJob& job, NativeHdrWaveformResult& out);

}  // namespace hdr_scope_job