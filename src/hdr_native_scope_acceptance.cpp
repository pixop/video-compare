#include "hdr_native_scope_acceptance.h"

namespace hdr_scope_job {

namespace {

template <typename Result>
bool accept_native_hdr_scope_payload(const Result& result, const NativeHdrResultAcceptance& acceptance) {
  if (!result.ok || result.epoch != acceptance.live_epoch) {
    return false;
  }
  if (result.submit_seq == 0 || result.submit_seq <= acceptance.last_applied_submit_seq) {
    return false;
  }

  if (acceptance.playing) {
    if (acceptance.playing_max_result_age_us > 0 && result.completed_at_us > 0 && acceptance.now_us > 0) {
      const int64_t age_us = acceptance.now_us - result.completed_at_us;

      if (age_us > acceptance.playing_max_result_age_us) {
        return false;
      }
    }

    return true;
  }

  if (acceptance.expected_left_key == nullptr || acceptance.expected_right_key == nullptr) {
    return false;
  }

  return result.left_key == *acceptance.expected_left_key && result.right_key == *acceptance.expected_right_key;
}

}  // namespace

bool accept_native_hdr_waveform_result(const NativeHdrWaveformResult& result, const NativeHdrResultAcceptance& acceptance) {
  return accept_native_hdr_scope_payload(result, acceptance);
}

bool accept_native_hdr_histogram_result(const NativeHdrHistogramResult& result, const NativeHdrResultAcceptance& acceptance) {
  return accept_native_hdr_scope_payload(result, acceptance);
}

bool accept_native_hdr_vectorscope_result(const NativeHdrVectorscopeResult& result, const NativeHdrResultAcceptance& acceptance) {
  return accept_native_hdr_scope_payload(result, acceptance);
}

}  // namespace hdr_scope_job