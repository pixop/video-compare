#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include "hdr_native_scope_acceptance.h"

static int fail(const char* msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

static hdr_scope_job::NativeHdrResultAcceptance make_acceptance(const bool playing, const uint64_t epoch, const uint64_t last_applied, const std::string& left, const std::string& right, const int64_t now_us) {
  hdr_scope_job::NativeHdrResultAcceptance acceptance;
  acceptance.playing = playing;
  acceptance.live_epoch = epoch;
  acceptance.last_applied_submit_seq = last_applied;

  acceptance.expected_left_key = &left;
  acceptance.expected_right_key = &right;

  acceptance.now_us = now_us;
  acceptance.playing_max_result_age_us = 0;

  return acceptance;
}

static int test_play_accepts_stale_keys_current_epoch() {
  const std::string live_left = "L60";
  const std::string live_right = "R60";

  hdr_scope_job::NativeHdrWaveformResult result;
  result.ok = true;
  result.epoch = 2;
  result.submit_seq = 9;
  result.left_key = "L1";
  result.right_key = "R1";

  const auto acceptance = make_acceptance(true, 2, 8, live_left, live_right, 0);
  if (!hdr_scope_job::accept_native_hdr_waveform_result(result, acceptance)) {
    return fail("playing must accept latest epoch result despite stale frame keys");
  }

  return EXIT_SUCCESS;
}

static int test_buffer_playback_accepts_late_raster_until_paused() {
  if (hdr_scope_job::scope_playback_submit_interval_us(true) != 100000 || hdr_scope_job::scope_playback_submit_interval_us(false) != 250000) {
    return fail("buffer playback should sample the waveform faster without changing live decode cadence");
  }

  const std::string left = "L6";
  const std::string right = "R6";

  hdr_scope_job::NativeHdrWaveformResult raster;
  raster.ok = true;
  raster.epoch = 2;
  raster.submit_seq = 5;
  raster.left_key = "L2";
  raster.right_key = "R2";

  const bool decoder_playing = false;

  const auto playing = make_acceptance(hdr_scope_job::scope_playback_active(decoder_playing, true), 2, 4, left, right, 0);

  if (!hdr_scope_job::accept_native_hdr_waveform_result(raster, playing)) {
    return fail("buffer playback must accept a raster after the displayed frame advances");
  }

  const auto paused = make_acceptance(hdr_scope_job::scope_playback_active(decoder_playing, false), 2, 4, left, right, 0);

  if (hdr_scope_job::accept_native_hdr_waveform_result(raster, paused)) {
    return fail("stopping buffer playback must require matching keys again");
  }

  if (!hdr_scope_job::scope_playback_active(true, false)) {
    return fail("decoder playback must still be considered active");
  }

  return EXIT_SUCCESS;
}

static int test_play_rejects_old_epoch() {
  hdr_scope_job::NativeHdrWaveformResult result;
  result.ok = true;
  result.epoch = 1;
  result.submit_seq = 10;
  result.left_key = "L";
  result.right_key = "R";

  const std::string left = "L";
  const std::string right = "R";

  const auto acceptance = make_acceptance(true, 2, 0, left, right, 0);
  if (hdr_scope_job::accept_native_hdr_waveform_result(result, acceptance)) {
    return fail("playing must reject old epoch");
  }

  return EXIT_SUCCESS;
}

static int test_paused_requires_exact_keys() {
  const std::string expect_left = "Lpause";
  const std::string expect_right = "Rpause";

  hdr_scope_job::NativeHdrWaveformResult good;
  good.ok = true;
  good.epoch = 3;
  good.submit_seq = 4;
  good.left_key = expect_left;
  good.right_key = expect_right;

  auto acceptance = make_acceptance(false, 3, 3, expect_left, expect_right, 0);
  if (!hdr_scope_job::accept_native_hdr_waveform_result(good, acceptance)) {
    return fail("paused must accept matching keys");
  }

  hdr_scope_job::NativeHdrWaveformResult wrong_keys = good;
  wrong_keys.submit_seq = 5;
  wrong_keys.left_key = "other";

  if (hdr_scope_job::accept_native_hdr_waveform_result(wrong_keys, acceptance)) {
    return fail("paused must reject wrong frame keys");
  }

  return EXIT_SUCCESS;
}

static int test_vectorscope_result_acceptance() {
  const std::string left = "Lpause";
  const std::string right = "Rpause";

  hdr_scope_job::NativeHdrVectorscopeResult result;
  result.ok = true;
  result.epoch = 3;
  result.submit_seq = 5;
  result.left_key = left;
  result.right_key = right;

  auto acceptance = make_acceptance(false, 3, 4, left, right, 0);

  const auto accepts = [&] { return hdr_scope_job::accept_native_hdr_vectorscope_result(result, acceptance); };
  if (!accepts()) {
    return fail("paused F2 must accept the live epoch with exact keys and a newer sequence");
  }

  result.left_key = "Lprevious";

  if (accepts()) {
    return fail("paused F2 must reject a stale left key");
  }

  result.left_key = left;
  result.right_key = "Rprevious";

  if (accepts()) {
    return fail("paused F2 must reject a stale right key");
  }

  acceptance.playing = true;

  if (!accepts()) {
    return fail("playing F2 may accept stale keys in the live epoch");
  }

  --result.epoch;

  if (accepts()) {
    return fail("playing F2 must reject an old epoch even with a newer sequence");
  }

  ++result.epoch;
  result.submit_seq = acceptance.last_applied_submit_seq;

  if (accepts()) {
    return fail("playing F2 must reject a duplicate sequence");
  }

  return EXIT_SUCCESS;
}

static int test_rejects_retrograde_sequence() {
  const std::string left = "L";
  const std::string right = "R";

  hdr_scope_job::NativeHdrWaveformResult result;
  result.ok = true;
  result.epoch = 1;
  result.submit_seq = 4;
  result.left_key = left;
  result.right_key = right;

  const auto acceptance = make_acceptance(true, 1, 6, left, right, 0);
  if (hdr_scope_job::accept_native_hdr_waveform_result(result, acceptance)) {
    return fail("must reject retrograde submit_seq");
  }

  return EXIT_SUCCESS;
}

static int test_playing_result_age_rejects_stale_raster() {
  hdr_scope_job::NativeHdrWaveformResult result;
  result.ok = true;
  result.epoch = 1;
  result.submit_seq = 3;
  result.left_key = "L0";
  result.right_key = "R0";
  result.completed_at_us = 1'000'000;

  auto acceptance = make_acceptance(true, 1, 2, "L10", "R10", 1'350'000);
  acceptance.playing_max_result_age_us = 200'000;

  if (hdr_scope_job::accept_native_hdr_waveform_result(result, acceptance)) {
    return fail("playing age gate must drop results older than playing_max_result_age_us");
  }

  acceptance.now_us = 1'150'000;

  if (!hdr_scope_job::accept_native_hdr_waveform_result(result, acceptance)) {
    return fail("playing age gate must accept fresh results within the limit");
  }

  return EXIT_SUCCESS;
}

static int test_playing_result_age_zero_keeps_late_raster() {
  hdr_scope_job::NativeHdrWaveformResult result;
  result.ok = true;
  result.epoch = 1;
  result.submit_seq = 8;
  result.completed_at_us = 500'000;

  const std::string left = "L";
  const std::string right = "R";

  auto acceptance = make_acceptance(true, 1, 7, left, right, 900'000);
  acceptance.playing_max_result_age_us = 0;

  if (!hdr_scope_job::accept_native_hdr_waveform_result(result, acceptance)) {
    return fail("production playing_max_result_age_us=0 must keep 200ms-late rasters");
  }

  return EXIT_SUCCESS;
}

static int test_pause_edge_submit_policy() {
  if (!hdr_scope_job::native_hdr_submit_allowed(true, false, true, true)) {
    return fail("pause edge must allow submit even when scope bitmap unchanged");
  }

  if (hdr_scope_job::native_hdr_submit_allowed(true, false, false, false)) {
    return fail("without pause edge, interval gate must block submit");
  }

  return EXIT_SUCCESS;
}

static int test_paused_submit_once_then_reject_unchanged_polls() {
  if (!hdr_scope_job::native_hdr_submit_allowed(true, false, true, true)) {
    return fail("pause edge with interval open must force one submission");
  }

  if (hdr_scope_job::native_hdr_submit_allowed(true, false, false, true)) {
    return fail("unchanged paused polls must not submit when interval gate is open");
  }

  if (!hdr_scope_job::native_hdr_submit_allowed(true, false, true, true)) {
    return fail("forward step must force another submission with interval open");
  }

  if (hdr_scope_job::native_hdr_submit_allowed(true, false, false, true)) {
    return fail("unchanged paused polls after forward step must not resubmit");
  }

  return EXIT_SUCCESS;
}

static int test_60fps_simulation_with_200ms_raster() {
  const uint64_t epoch = 1;
  uint64_t last_applied = 0;
  const int64_t frame_period_us = 16667;
  const int frame_count = 60;
  const int64_t raster_delay_us = 200000;
  int64_t now_us = 1000000;

  uint64_t submit_seq = 0;
  const int submitted_at_frame = 5;

  for (int frame = 0; frame < frame_count; ++frame) {
    const std::string left = "L" + std::to_string(frame);
    const std::string right = "R" + std::to_string(frame);

    if (frame == submitted_at_frame) {
      ++submit_seq;
    }

    if (frame == submitted_at_frame + 12) {
      hdr_scope_job::NativeHdrWaveformResult result;
      result.ok = true;
      result.epoch = epoch;
      result.submit_seq = submit_seq;
      result.left_key = "L" + std::to_string(submitted_at_frame);
      result.right_key = "R" + std::to_string(submitted_at_frame);
      result.completed_at_us = now_us - raster_delay_us;

      const auto acceptance = make_acceptance(true, epoch, last_applied, left, right, now_us);
      if (!hdr_scope_job::accept_native_hdr_waveform_result(result, acceptance)) {
        return fail("200ms-late playing result should still apply at current epoch");
      }

      last_applied = result.submit_seq;
    }

    now_us += frame_period_us;
  }

  if (last_applied != submit_seq) {
    return fail("simulation must apply raster result while advancing at 60fps");
  }

  return EXIT_SUCCESS;
}

static int test_submit_gate_decoupled_from_poll() {
  if (hdr_scope_job::native_hdr_submit_allowed(false, true, false, true)) {
    return fail("submit must not run when display repaint gate is false");
  }

  if (hdr_scope_job::native_hdr_submit_allowed(false, true, true, true)) {
    return fail("submit must stay gated when display repaint gate is false even on pause edge");
  }

  if (!hdr_scope_job::native_hdr_submit_allowed(true, true, false, true)) {
    return fail("submit allowed when display refreshed and scope changed");
  }

  return EXIT_SUCCESS;
}

int main() {
  if (test_submit_gate_decoupled_from_poll() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_play_accepts_stale_keys_current_epoch() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_buffer_playback_accepts_late_raster_until_paused() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_play_rejects_old_epoch() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  if (test_paused_requires_exact_keys() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_vectorscope_result_acceptance() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_rejects_retrograde_sequence() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  if (test_60fps_simulation_with_200ms_raster() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_playing_result_age_rejects_stale_raster() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_playing_result_age_zero_keeps_late_raster() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  if (test_pause_edge_submit_policy() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_paused_submit_once_then_reject_unchanged_polls() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_native_scope_acceptance: OK\n";
  return EXIT_SUCCESS;
}