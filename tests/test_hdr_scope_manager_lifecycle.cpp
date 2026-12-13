#define SDL_MAIN_HANDLED
#include "frame_metadata.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "scope_manager.h"
#include "video_frame_buffer_pool.h"
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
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

void test_f2_close_reopen_drops_pending_result() {
  ScopesConfig config{};
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 96, 64, 40);
  AVFrame* right = make_rgb48(pool, 96, 64, 41);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 96, 64, 96, 64, {0, 0, 96, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "pending F2 submit");
  int window_count = 0;
  SDL_Window** windows = SDL_GetWindows(&window_count);
  check(windows != nullptr && window_count > 0, "F2 window must exist while work is pending");
  SDL_Event event{};
  event.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
  event.window.windowID = SDL_GetWindowID(windows[0]);
  check(manager.handle_event(event), "window-close event must reach the vectorscope");
  manager.reconcile();
  check(!manager.has_any(), "reconcile must destroy the closed vectorscope");
  manager.wait_all();
  const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  check(!manager.poll_native_hdr_waveform_ready(left_key, right_key, true, now_us), "a closed window must not accept the in-flight result");
  check(manager.request_toggle(ScopeWindow::Type::Vectorscope), "reopen vectorscope");
  check(!manager.poll_native_hdr_waveform_ready(left_key, right_key, false, now_us), "reopen must not publish the obsolete job");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "reopened vectorscope starts without the stale trace");
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 96, 64, 96, 64, {0, 0, 48, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "fresh submit after reopen");
  poll_until_applied(manager, left_key, right_key, false, false, true, true);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "matching playing epoch must apply the fresh F2 result");
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 96, 64, 96, 64, {8, 0, 40, 40}, config.width / 2, config.height, "paused-left", "paused-right", 100.0F),
        "paused-key submit");
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  const int64_t later_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  check(!manager.poll_native_hdr_waveform_ready(left_key, right_key, false, later_us), "paused poll must reject a result whose frame keys differ");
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