#include "hdr_luminance_waveform_slice.h"
#include <algorithm>
#include <cstdlib>
#include <thread>

namespace hdr_luminance_waveform {

namespace {

constexpr int kMinSampleRowsForParallel = 256;
constexpr int kMaxRowSlices = 8;

int parse_slice_env() {
  const char* env = std::getenv("HDR_WAVEFORM_ROW_SLICES");

  if (env == nullptr || env[0] == '\0') {
    return 0;
  }

  const int parsed = std::atoi(env);
  if (parsed <= 0) {
    return 0;
  }

  return std::min(parsed, kMaxRowSlices);
}

}  // namespace

int configured_waveform_row_slices() {
  return parse_slice_env();
}

int effective_waveform_row_slices(const int sample_rows, const int sample_width) {
  (void)sample_width;

  const int requested = configured_waveform_row_slices();
  if (requested <= 1) {
    return 1;
  }
  if (sample_rows < kMinSampleRowsForParallel) {
    return 1;
  }

  const unsigned int hc = std::thread::hardware_concurrency();
  int budget = requested;

  if (hc >= 4U) {
    budget = std::min(budget, static_cast<int>(hc) - 2);
  } else if (hc >= 2U) {
    budget = std::min(budget, static_cast<int>(hc) - 1);
  }

  budget = std::max(1, budget);
  budget = std::min(budget, sample_rows);

  return budget;
}

}  // namespace hdr_luminance_waveform