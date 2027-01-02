#pragma once

#include <cstdint>

namespace frame_buffer_budget {

// Warn when the history alone can reach one quarter of installed RAM.
// Target just below the warning threshold, leaving most RAM for decoding, rendering, and other apps.
// Zero means that there is no useful reduction to suggest.
inline uint64_t suggested_frame_count(const uint64_t bytes_per_frame_set, const uint64_t frames_per_input, const int system_ram_mib) {
  if (bytes_per_frame_set == 0 || frames_per_input <= 1 || system_ram_mib <= 0) {
    return 0;
  }

  const uint64_t system_bytes = static_cast<uint64_t>(system_ram_mib) * 1024 * 1024;
  const uint64_t threshold = system_bytes / 4;

  // Compare without multiplying by the requested frame count (which could overflow).
  if (bytes_per_frame_set <= (threshold - 1) / frames_per_input) {
    return 0;
  }

  const uint64_t target = (system_bytes * 24 / 100) / bytes_per_frame_set;

  return target == 0 ? 1 : target;
}

}  // namespace frame_buffer_budget
