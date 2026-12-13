#define SDL_MAIN_HANDLED
#include "frame_metadata.h"
#include "hdr_scope_job.h"
#include "hdr_scope_playback.h"
#include "hdr_scope_waveform_result.h"
#include "scope_manager.h"
#include "video_frame_buffer_pool.h"
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
void check(const bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

AVFrame* make_rgb48(VideoFrameBufferPool& pool, const int w, const int h, const int64_t pts) {
  AVFrame* frame = av_frame_alloc();
  frame->width = w;
  frame->height = h;
  frame->format = AV_PIX_FMT_RGB48LE;
  pool.allocate(frame, w, h, AV_PIX_FMT_RGB48LE);
  frame->pts = pts;
  frame->color_trc = AVCOL_TRC_SMPTE2084;
  frame->color_primaries = AVCOL_PRI_BT2020;
  frame->color_range = AVCOL_RANGE_JPEG;
  FrameMetadata::set_filter_generation(frame, 0);
  FrameMetadata::set_key(frame, FrameMetadata::make_frame_key(frame));
  return frame;
}

void poll_until_applied(ScopeManager& manager, const std::string& left_key, const std::string& right_key, const bool need_waveform, const bool need_histogram, const bool need_vectorscope,
                       const bool playing = false) {
  for (int attempt = 0; attempt < 200; ++attempt) {
    const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    manager.poll_native_hdr_waveform_ready(left_key, right_key, playing, now_us);
    manager.render_native_hdr_waveform_if_needed();
     const bool waveform = !need_waveform || manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform);
    const bool histogram = !need_histogram || manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram);
    const bool vectorscope = !need_vectorscope || manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope);
    if (waveform && histogram && vectorscope) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  throw std::runtime_error("timed out waiting for native HDR scope result");
}

void test_dual_scope_job_produces_waveform_and_histogram() {
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 1);
  AVFrame* right = make_rgb48(pool, 64, 64, 1);
  hdr_scope_job::NativeHdrWaveformJob job;
  job.output_mask = hdr_scope_job::kNativeHdrOutputWaveform | hdr_scope_job::kNativeHdrOutputHistogram;
  job.roi_x = 0;
  job.roi_y = 0;
  job.roi_w = 64;
  job.roi_h = 64;
  job.fit = ConversionFit::Stretch;
  job.left_content_w = 64;
  job.left_content_h = 64;
  job.right_content_w = 64;
  job.right_content_h = 64;
  job.pane_width = 512;
  job.pane_height = 256;
  check(hdr_scope_job::fill_frame_refs(job, left, right), "fill_frame_refs");
  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);
  check(completed.waveform.ok, "dual-scope job must rasterize waveform");
  check(completed.histogram.ok, "dual-scope job must compute histogram");
  av_frame_free(&left);
  av_frame_free(&right);
}

void test_no_worker_until_valid_submit() {
  ScopesConfig config{};
  config.waveform = true;
  ScopeManager manager(config, true, 0, true);
  check(!manager.native_hdr_waveform_worker_running(), "native HDR waveform worker must not start at construction");

  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 1);
  AVFrame* right = make_rgb48(pool, 64, 64, 1);
  const bool rejected = manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 0, 0}, config.width / 2, config.height, "L", "R", 100.0F);
  check(!rejected, "invalid ROI submit should return false");
  check(!manager.native_hdr_waveform_worker_running(), "invalid ROI must not start the worker");

  const bool accepted = manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 32, 32}, config.width / 2, config.height, "L", "R", 100.0F);
  check(accepted, "valid submit should succeed");
  check(manager.native_hdr_waveform_worker_running(), "first valid submit must start the worker");

  manager.wait_all();
  av_frame_free(&left);
  av_frame_free(&right);
}

void test_native_hdr_without_waveform_scope() {
  ScopesConfig config{};
  ScopeManager manager(config, false, 0, true);
  check(!manager.native_hdr_waveform_worker_running(), "no scopes open must not start waveform worker");
}

void test_close_one_scope_while_paused_keeps_survivor_preview() {
  ScopesConfig config{};
  config.histogram = true;
  config.waveform = true;
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 10);
  AVFrame* right = make_rgb48(pool, 64, 64, 10);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 64, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "initial dual-scope submit");
  poll_until_applied(manager, left_key, right_key, true, true, false);
  manager.render_native_hdr_waveform_if_needed();
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "waveform preview must be retained after apply");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "histogram preview must be retained after apply");

  check(!manager.request_toggle(ScopeWindow::Type::Histogram), "toggle should close histogram");
  check(manager.native_hdr_scope_resubmit_due_pending(), "closing one scope must mark resubmit for survivor");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "waveform preview must survive histogram close while paused");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "closed histogram must not retain preview");

  av_frame_free(&left);
  av_frame_free(&right);
}

void test_triple_scope_job_includes_vectorscope() {
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 1);
  AVFrame* right = make_rgb48(pool, 64, 64, 1);
  hdr_scope_job::NativeHdrWaveformJob job;
  job.output_mask = hdr_scope_job::kNativeHdrOutputWaveform | hdr_scope_job::kNativeHdrOutputHistogram | hdr_scope_job::kNativeHdrOutputVectorscope;
  job.roi_x = 0;
  job.roi_y = 0;
  job.roi_w = 64;
  job.roi_h = 64;
  job.fit = ConversionFit::Stretch;
  job.left_content_w = 64;
  job.left_content_h = 64;
  job.right_content_w = 64;
  job.right_content_h = 64;
  job.pane_width = 512;
  job.pane_height = 256;
  check(hdr_scope_job::fill_frame_refs(job, left, right), "fill_frame_refs");
  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);
  check(completed.waveform.ok, "triple-scope job must rasterize waveform");
  check(completed.histogram.ok, "triple-scope job must compute histogram");
  check(completed.vectorscope.ok, "triple-scope job must compute vectorscope");
  check(completed.vectorscope.vectorscope_data_valid, "vectorscope density counts must be published");
  check(completed.vectorscope.rgb.empty(), "worker must not rasterize vectorscope bitmap");
  av_frame_free(&left);
  av_frame_free(&right);
}

void test_open_vectorscope_preserves_f1_f3_preview() {
  ScopesConfig config{};
  config.histogram = true;
  config.waveform = true;
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 30);
  AVFrame* right = make_rgb48(pool, 64, 64, 30);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 64, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "initial dual-scope submit");
  poll_until_applied(manager, left_key, right_key, true, true, false);
  check(manager.request_toggle(ScopeWindow::Type::Vectorscope), "open vectorscope");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "waveform preview must survive vectorscope open");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "histogram preview must survive vectorscope open");
  check(manager.native_hdr_scope_resubmit_due_pending(), "opening vectorscope must request one fresh job");
  av_frame_free(&left);
  av_frame_free(&right);
}

void test_vectorscope_manager_lifecycle() {
  ScopesConfig config{};
  config.histogram = true;
  config.waveform = true;
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 20);
  AVFrame* right = make_rgb48(pool, 64, 64, 20);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 64, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "initial triple-scope submit");
  poll_until_applied(manager, left_key, right_key, true, true, true);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "vectorscope preview retained");
  check(!manager.request_toggle(ScopeWindow::Type::Waveform), "close waveform");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "histogram survives waveform close");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "vectorscope survives waveform close");
  av_frame_free(&left);
  av_frame_free(&right);
}

void test_closed_scopes_refuse_submit() {
  ScopesConfig config{};
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 32, 32, 1);
  AVFrame* right = make_rgb48(pool, 32, 32, 1);
  check(!manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 32, 32, 32, 32, {0, 0, 32, 32}, config.width / 2, config.height, "L", "R", 100.0F),
        "submit with every scope closed must be refused");
  check(!manager.native_hdr_waveform_worker_running(), "refused submit must not start the native worker");
  av_frame_free(&left);
  av_frame_free(&right);
}

void wait_until(const std::function<bool()>& ready, const char* message) {
  for (int attempt = 0; attempt < 2000; ++attempt) {
    if (ready()) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  throw std::runtime_error(message);
}

void retag_frame(AVFrame* frame, const int64_t pts) {
  frame->pts = pts;
  FrameMetadata::set_filter_generation(frame, 0);
  FrameMetadata::set_key(frame, FrameMetadata::make_frame_key(frame));
}

void service_playback(ScopeManager& manager, hdr_scope_playback::Session& session, AVFrame* left, AVFrame* right, const ScopeWindow::Roi& roi, const bool decoder_playing, const bool buffer_playing,
                      const bool swapped, const int forward_frames, const bool allow_submit, const int64_t now_us) {
  hdr_scope_playback::service(session, manager, left, right, roi, ConversionFit::Stretch, 512, 256, 100.0F, decoder_playing, buffer_playing, swapped, forward_frames, allow_submit, now_us);
}

void wait_for_applied_submit(ScopeManager& manager, hdr_scope_playback::Session& session, AVFrame* left, AVFrame* right, const ScopeWindow::Roi& roi, const bool decoder_playing,
                             const bool buffer_playing, const bool swapped, const int64_t now_us, const uint64_t min_submit_count, const char* message) {
  wait_until(
      [&]() {
        service_playback(manager, session, left, right, roi, decoder_playing, buffer_playing, swapped, 0, true, now_us);
        if (manager.native_hdr_submit_count() < min_submit_count) {
          return false;
        }
        // A retained preview from an older job is not this submit. Wait until that job has been polled.
        if (manager.native_hdr_scope_busy() || manager.native_hdr_result_pending()) {
          return false;
        }
        return manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope);
      },
      message);
}

void wait_preview(ScopeManager& manager, hdr_scope_playback::Session& session, AVFrame* left, AVFrame* right, const ScopeWindow::Roi& roi, const bool decoder_playing, const bool buffer_playing,
                  const bool swapped, const int64_t now_us) {
  wait_for_applied_submit(manager, session, left, right, roi, decoder_playing, buffer_playing, swapped, now_us, manager.native_hdr_submit_count(),
                          "timed out waiting for the intended playback job to apply");
}

void test_f2_close_reopen_drops_pending_result() {
  ScopesConfig config{};
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 96, 64, 40);
  AVFrame* right = make_rgb48(pool, 96, 64, 41);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  manager.set_native_hdr_compute_gate(true);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 96, 64, 96, 64, {0, 0, 96, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "pending F2 submit");
  wait_until([&]() { return manager.native_hdr_compute_entered(); }, "old F2 job must enter compute before close");
  int window_count = 0;
  SDL_Window** windows = SDL_GetWindows(&window_count);
  check(windows != nullptr && window_count > 0, "F2 window must exist while work is pending");
  SDL_Event event{};
  event.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
  event.window.windowID = SDL_GetWindowID(windows[0]);
  check(manager.handle_event(event), "window-close event must reach the vectorscope");
  manager.reconcile();
  check(!manager.has_any(), "reconcile must destroy the closed vectorscope");
  check(manager.request_toggle(ScopeWindow::Type::Vectorscope), "reopen vectorscope");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "reopened vectorscope starts without the stale trace");
  manager.set_native_hdr_compute_gate(false);
  wait_until([&]() { return !manager.native_hdr_scope_busy(); }, "the in-flight F2 job must finish after the gate opens");
  check(!manager.native_hdr_result_pending(), "a stale epoch must not publish after reopen");
  const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  check(!manager.poll_native_hdr_waveform_ready(left_key, right_key, false, now_us), "reopen must not publish the obsolete job");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "obsolete completion must not paint the reopened vectorscope");

  const auto reject_paused_key = [&](const std::string& expect_left, const std::string& expect_right, const char* message) {
    check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 96, 64, 96, 64, {0, 0, 96, 64}, config.width / 2, config.height, left_key, right_key, 100.0F), message);
    wait_until([&]() { return manager.native_hdr_result_pending(); }, "paused F2 completion must be observed before the key check");
    const int64_t poll_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    check(!manager.poll_native_hdr_waveform_ready(expect_left, expect_right, false, poll_us), message);
    check(!manager.native_hdr_result_pending(), "a rejected paused result is consumed");
    check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), message);
  };
  reject_paused_key("other-left", right_key, "paused poll must reject a mismatched left key");
  reject_paused_key(left_key, "other-right", "paused poll must reject a mismatched right key");
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 96, 64, 96, 64, {0, 0, 96, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "matching paused submit");
  wait_until([&]() { return manager.native_hdr_result_pending(); }, "matching paused F2 result must complete");
  const int64_t match_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  check(manager.poll_native_hdr_waveform_ready(left_key, right_key, false, match_us), "paused poll must accept both current frame keys");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "matching paused keys must retain the vectorscope");
  av_frame_free(&left);
  av_frame_free(&right);
}

void test_refresh_pending_until_replacement_submit() {
  ScopesConfig config{};
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  hdr_scope_playback::Session session;
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 48, 7);
  AVFrame* right = make_rgb48(pool, 64, 48, 8);
  const ScopeWindow::Roi roi{0, 0, 64, 48};
  constexpr int64_t kT0 = 8000000;

  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0);
  wait_for_applied_submit(manager, session, left, right, roi, true, false, false, kT0, 1, "initial playing job must apply");
  const uint64_t before_pause = manager.native_hdr_submit_count();
  service_playback(manager, session, left, right, roi, false, false, false, 0, false, kT0 + 100000);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "a poll-only pause edge must clear the trace");
  check(manager.native_hdr_submit_count() == before_pause, "a poll-only pause edge must not submit");
  check(session.refresh_pending, "a blocked pause refresh must stay pending");
  service_playback(manager, session, left, right, roi, false, false, false, 0, true, kT0 + 200000);
  check(manager.native_hdr_submit_count() == before_pause + 1, "the next permitted paused tick must submit the pending refresh");
  check(!session.refresh_pending, "a successful replacement submit clears the pending refresh");
  wait_for_applied_submit(manager, session, left, right, roi, false, false, false, kT0 + 200000, before_pause + 1, "pause replacement must apply");

  const uint64_t with_preview = manager.native_hdr_submit_count();
  const ScopeWindow::Roi empty{0, 0, 0, 0};
  hdr_scope_playback::sync_view(session, manager, empty, false, true);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "an empty ROI must clear the paused trace");
  service_playback(manager, session, left, right, empty, false, false, false, 0, true, kT0 + 300000);
  check(manager.native_hdr_submit_count() == with_preview, "an empty ROI must not submit");
  check(session.refresh_pending, "an empty ROI must keep the refresh pending");
  hdr_scope_playback::sync_view(session, manager, roi, false, true);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "restoring the same ROI must not paint before the replacement job");
  service_playback(manager, session, left, right, roi, false, false, false, 0, true, kT0 + 400000);
  check(manager.native_hdr_submit_count() == with_preview + 1, "restoring the cached ROI must submit while the refresh is pending");
  check(!session.refresh_pending, "restoring the cached ROI clears the pending refresh on submit");
  wait_for_applied_submit(manager, session, left, right, roi, false, false, false, kT0 + 400000, with_preview + 1, "restored ROI must publish a replacement trace");
  service_playback(manager, session, left, right, roi, false, false, false, 0, true, kT0 + 500000);
  check(manager.native_hdr_submit_count() == with_preview + 1, "a settled paused sample must not submit again");

  av_frame_free(&left);
  av_frame_free(&right);
}

void test_close_scope_resubmits_inside_playback_interval() {
  ScopesConfig config{};
  config.waveform = true;
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  hdr_scope_playback::Session session;
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 48, 4);
  AVFrame* right = make_rgb48(pool, 64, 48, 5);
  const ScopeWindow::Roi roi{0, 0, 64, 48};
  constexpr int64_t kT0 = 9000000;

  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0);
  wait_for_applied_submit(manager, session, left, right, roi, true, false, false, kT0, 1, "F1+F2 job must apply before the gated resubmit");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "waveform preview must exist before close");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "vectorscope preview must exist before close");

  manager.set_native_hdr_compute_gate(true);
  retag_frame(left, 6);
  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0 + 250000);
  check(manager.native_hdr_submit_count() == 2, "a new frame at the interval must submit the gated F1+F2 job");
  wait_until([&]() { return manager.native_hdr_compute_entered(); }, "gated F1+F2 job must enter compute");
  check(!manager.request_toggle(ScopeWindow::Type::Waveform), "close waveform while the joint job is in flight");
  check(manager.native_hdr_scope_resubmit_due_pending(), "closing waveform must mark one survivor resubmit");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "closed waveform must drop its preview");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "closing waveform must keep the vectorscope preview");

  const uint64_t before_close_submit = manager.native_hdr_submit_count();
  service_playback(manager, session, left, right, roi, true, false, false, 0, false, kT0 + 300000);
  check(manager.native_hdr_submit_count() == before_close_submit, "a poll-only tick must not submit the survivor");
  check(manager.native_hdr_scope_resubmit_due_pending(), "a poll-only tick must leave the survivor resubmit pending");
  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0 + 300000);
  check(manager.native_hdr_submit_count() == before_close_submit + 1, "the next eligible repaint must submit one survivor job inside the playback interval");
  check(!manager.native_hdr_scope_resubmit_due_pending(), "the survivor submit must consume the resubmit flag");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "the in-flight joint job must not replace the vectorscope preview");
  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0 + 400000);
  check(manager.native_hdr_submit_count() == before_close_submit + 1, "unchanged frames inside the interval must not submit another survivor job");

  manager.set_native_hdr_compute_gate(false);
  wait_for_applied_submit(manager, session, left, right, roi, true, false, false, kT0 + 400000, before_close_submit + 1, "the survivor job must apply");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "the survivor vectorscope must publish");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "the closed waveform must stay closed");

  av_frame_free(&left);
  av_frame_free(&right);
}

void test_f2_playback_invalidation() {
  ScopesConfig config{};
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  hdr_scope_playback::Session session;
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 48, 1);
  AVFrame* right = make_rgb48(pool, 64, 48, 2);
  const ScopeWindow::Roi roi{0, 0, 64, 48};
  constexpr int64_t kT0 = 5000000;

  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0);
  check(manager.native_hdr_submit_count() == 1, "normal playback must submit the first F2 job");
  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0 + 100000);
  check(manager.native_hdr_submit_count() == 1, "an unchanged frame inside 250 ms must not submit again");
  retag_frame(left, 3);
  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0 + 100000);
  check(manager.native_hdr_submit_count() == 1, "normal playback must not submit before 250 ms");
  service_playback(manager, session, left, right, roi, true, false, false, 0, true, kT0 + 250000);
  check(manager.native_hdr_submit_count() == 2, "normal playback must submit once the 250 ms interval has elapsed");
  wait_preview(manager, session, left, right, roi, true, false, false, kT0 + 250000);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "playing F2 result must be retained");

  hdr_scope_playback::Session buffered;
  retag_frame(left, 10);
  retag_frame(right, 11);
  service_playback(manager, buffered, left, right, roi, false, true, false, 0, true, kT0);
  const uint64_t buffered_base = manager.native_hdr_submit_count();
  retag_frame(left, 12);
  service_playback(manager, buffered, left, right, roi, false, true, false, 0, true, kT0 + 50000);
  check(manager.native_hdr_submit_count() == buffered_base, "buffered playback must keep the 100 ms interval");
  service_playback(manager, buffered, left, right, roi, false, true, false, 0, true, kT0 + 100000);
  check(manager.native_hdr_submit_count() == buffered_base + 1, "buffered playback must submit at 100 ms");
  const uint64_t buffered_job = manager.native_hdr_submit_count();
  wait_for_applied_submit(manager, buffered, left, right, roi, false, true, false, kT0 + 100000, buffered_job, "buffered playback job must apply before pause");
  check(!manager.native_hdr_scope_busy() && !manager.native_hdr_result_pending(), "buffered job must be settled before the pause poll");

  const uint64_t before_pause = manager.native_hdr_submit_count();
  manager.set_native_hdr_compute_gate(true);
  service_playback(manager, buffered, left, right, roi, false, false, false, 0, true, kT0 + 100000);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "play-to-pause must clear the previous trace");
  check(manager.native_hdr_submit_count() == before_pause + 1, "play-to-pause must force one new submit");
  wait_until([&]() { return manager.native_hdr_compute_entered(); }, "play-to-pause submit must reach the worker");
  manager.set_native_hdr_compute_gate(false);
  wait_preview(manager, buffered, left, right, roi, false, false, false, kT0 + 200000);
  const uint64_t paused_count = manager.native_hdr_submit_count();
  service_playback(manager, buffered, left, right, roi, false, false, false, 0, true, kT0 + 300000);
  check(manager.native_hdr_submit_count() == paused_count, "a paused repeat without a step must not submit");
  service_playback(manager, buffered, left, right, roi, false, false, false, 1, true, kT0 + 300000);
  check(manager.native_hdr_submit_count() == paused_count + 1, "a paused step must submit");
  const uint64_t step_job = manager.native_hdr_submit_count();
  wait_for_applied_submit(manager, buffered, left, right, roi, false, false, false, kT0 + 300000, step_job, "paused-step job must apply before seek");
  check(!manager.native_hdr_compute_entered() && !manager.native_hdr_scope_busy() && !manager.native_hdr_result_pending(), "paused-step job must leave compute before the seek gate");

  manager.set_native_hdr_compute_gate(true);
  retag_frame(right, 20);
  const uint64_t before_seek = manager.native_hdr_submit_count();
  service_playback(manager, buffered, left, right, roi, true, false, false, 0, true, kT0 + 600000);
  check(manager.native_hdr_submit_count() == before_seek + 1, "seek's new frame must submit");
  const uint64_t seek_job = manager.native_hdr_submit_count();
  wait_until([&]() { return manager.native_hdr_compute_entered() && manager.native_hdr_submit_count() == seek_job && manager.native_hdr_scope_busy(); },
             "seek job must be in compute before invalidation");
  hdr_scope_playback::invalidate(buffered, manager, true);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "seek invalidation must clear the trace");
  manager.set_native_hdr_compute_gate(false);
  wait_until([&]() { return !manager.native_hdr_scope_busy(); }, "invalidated job must finish");
  check(!manager.native_hdr_result_pending(), "seek must drop the in-flight completion");
  manager.set_native_hdr_compute_gate(true);
  retag_frame(left, 21);
  service_playback(manager, buffered, left, right, roi, true, false, false, 0, true, kT0 + 900000);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "the dropped seek completion must not paint");
  manager.set_native_hdr_compute_gate(false);
  wait_until([&]() { return !manager.native_hdr_scope_busy(); }, "post-seek job must finish");
  service_playback(manager, buffered, left, right, roi, true, false, false, 0, true, kT0 + 900000);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "the post-seek frame must apply on the next poll");

  hdr_scope_playback::sync_view(buffered, manager, roi, true, true);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "swap must invalidate the trace");
  service_playback(manager, buffered, left, right, roi, true, false, true, 0, true, kT0 + 1200000);
  wait_preview(manager, buffered, left, right, roi, true, false, true, kT0 + 1200000);

  const ScopeWindow::Roi moved{4, 2, 40, 30};
  hdr_scope_playback::sync_view(buffered, manager, moved, true, true);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "ROI movement must invalidate the trace");
  service_playback(manager, buffered, left, right, moved, true, false, true, 0, true, kT0 + 1500000);
  wait_preview(manager, buffered, left, right, moved, true, false, true, kT0 + 1500000);

  const ScopeWindow::Roi empty{0, 0, 0, 0};
  hdr_scope_playback::sync_view(buffered, manager, empty, true, true);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "an empty ROI must invalidate the trace");
  const uint64_t before_empty = manager.native_hdr_submit_count();
  service_playback(manager, buffered, left, right, empty, true, false, true, 0, true, kT0 + 1800000);
  check(manager.native_hdr_submit_count() == before_empty, "an empty ROI must not submit");

  hdr_scope_playback::sync_view(buffered, manager, roi, true, true);
  wait_preview(manager, buffered, left, right, roi, true, false, true, kT0 + 2100000);
  buffered.reset_sample();
  hdr_scope_playback::invalidate(buffered, manager, true);
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "rendition invalidation must clear the trace");
  const uint64_t before_rendition = manager.native_hdr_submit_count();
  service_playback(manager, buffered, left, right, roi, true, false, true, 0, true, kT0 + 2400000);
  check(manager.native_hdr_submit_count() == before_rendition + 1, "a rendition change must request one fresh result");
  wait_preview(manager, buffered, left, right, roi, true, false, true, kT0 + 2400000);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "rendition refresh must publish the new result");
  const uint64_t before_open = manager.native_hdr_submit_count();
  hdr_scope_playback::note_scope_set_changed(buffered);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "changing the open set must keep the current preview until the fresh result");
  service_playback(manager, buffered, left, right, roi, true, false, true, 0, true, kT0 + 2700000);
  check(manager.native_hdr_submit_count() == before_open + 1, "changing the open set must request one fresh result");

  av_frame_free(&left);
  av_frame_free(&right);
}
}  // namespace

int main() {
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
  SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::cerr << "SDL_Init failed: " << SDL_GetError() << "\n";
    return EXIT_FAILURE;
  }
  if (!TTF_Init()) {
    std::cerr << "TTF_Init failed: " << SDL_GetError() << "\n";
    SDL_Quit();
    return EXIT_FAILURE;
  }
  try {
    test_dual_scope_job_produces_waveform_and_histogram();
    test_native_hdr_without_waveform_scope();
    test_no_worker_until_valid_submit();
    test_close_one_scope_while_paused_keeps_survivor_preview();
    test_triple_scope_job_includes_vectorscope();
    test_open_vectorscope_preserves_f1_f3_preview();
    test_vectorscope_manager_lifecycle();
    test_closed_scopes_refuse_submit();
    test_f2_close_reopen_drops_pending_result();
    test_refresh_pending_until_replacement_submit();
    test_close_scope_resubmits_inside_playback_interval();
    test_f2_playback_invalidation();
    std::cout << "OK test_hdr_scope_manager_lifecycle\n";
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    TTF_Quit();
    SDL_Quit();
    return EXIT_FAILURE;
  }
  TTF_Quit();
  SDL_Quit();
  return EXIT_SUCCESS;
}