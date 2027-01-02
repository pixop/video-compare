#pragma once

#include <cstdint>
#include <string>
#include "hdr_scope_waveform_result.h"  // NativeHdrWaveformResult, NativeHdrHistogramResult

namespace hdr_scope_job {

// Buffered playback advances the displayed frames without playing the decoder.
inline bool scope_playback_active(const bool decoder_playing, const bool buffer_playing) {
  return decoder_playing || buffer_playing;
}

// Buffered loops do not continuously decode/convert new frames, so the scope can sample faster.
inline int64_t scope_playback_submit_interval_us(const bool buffer_playing) {
  return buffer_playing ? 100000 : 250000;
}

struct NativeHdrResultAcceptance {
  bool playing{false};
  uint64_t live_epoch{0};
  uint64_t last_applied_submit_seq{0};
  const std::string* expected_left_key{nullptr};
  const std::string* expected_right_key{nullptr};
  int64_t now_us{0};

  // During play only; 0 disables age gate (do not expire below worker latency).
  int64_t playing_max_result_age_us{0};
};

bool accept_native_hdr_waveform_result(const NativeHdrWaveformResult& result, const NativeHdrResultAcceptance& acceptance);
bool accept_native_hdr_histogram_result(const NativeHdrHistogramResult& result, const NativeHdrResultAcceptance& acceptance);
bool accept_native_hdr_vectorscope_result(const NativeHdrVectorscopeResult& result, const NativeHdrResultAcceptance& acceptance);

inline bool native_hdr_submit_allowed(const bool display_repaint_gate, const bool scope_state_changed, const bool force_paused_submit, const bool interval_ok) {
  return display_repaint_gate && (scope_state_changed || force_paused_submit) && interval_ok;
}

}  // namespace hdr_scope_job