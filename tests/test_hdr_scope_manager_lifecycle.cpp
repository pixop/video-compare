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

void poll_until_applied(ScopeManager& manager, const std::string& left_key, const std::string& right_key) {
  for (int attempt = 0; attempt < 200; ++attempt) {
    const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    manager.poll_native_hdr_waveform_ready(left_key, right_key, false, now_us);
    manager.render_native_hdr_waveform_if_needed();
    const bool waveform = manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform);
    const bool histogram = manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram);
    if (waveform && histogram) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  throw std::runtime_error("timed out waiting for native HDR scope result");
}

void poll_until_vectorscope(ScopeManager& manager, const std::string& left_key, const std::string& right_key) {
  for (int attempt = 0; attempt < 200; ++attempt) {
    const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    manager.poll_native_hdr_waveform_ready(left_key, right_key, false, now_us);
    manager.render_native_hdr_waveform_if_needed();
    if (manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope)) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  throw std::runtime_error("timed out waiting for vectorscope result");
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

void test_vectorscope_only_submits_f2_mask() {
  ScopesConfig config{};
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  check(!manager.native_hdr_waveform_worker_running(), "vectorscope-only must not start worker until submit");
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 20);
  AVFrame* right = make_rgb48(pool, 64, 64, 21);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 64, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "vectorscope submit");
  check(manager.native_hdr_waveform_worker_running(), "vectorscope submit must start worker");
  poll_until_vectorscope(manager, left_key, right_key);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "vectorscope preview retained");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "F2-only must not retain waveform");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "F2-only must not retain histogram");
  manager.wait_all();
  av_frame_free(&left);
  av_frame_free(&right);
}

void poll_until_all_native_scopes(ScopeManager& manager, const std::string& left_key, const std::string& right_key) {
  for (int attempt = 0; attempt < 200; ++attempt) {
    const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    manager.poll_native_hdr_waveform_ready(left_key, right_key, false, now_us);
    manager.render_native_hdr_waveform_if_needed();
    const bool waveform = manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform);
    const bool histogram = manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram);
    const bool vectorscope = manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope);
    if (waveform && histogram && vectorscope) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  throw std::runtime_error("timed out waiting for F1+F2+F3 scope previews");
}

void test_all_native_scopes_retained_together() {
  ScopesConfig config{};
  config.histogram = true;
  config.waveform = true;
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 40);
  AVFrame* right = make_rgb48(pool, 64, 64, 41);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 64, 64}, config.width / 2, config.height, left_key, right_key, 100.0F),
        "F1+F2+F3 submit");
  check(manager.native_hdr_waveform_worker_running(), "all native scopes must start one worker");
  poll_until_all_native_scopes(manager, left_key, right_key);
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Waveform), "F1+F2+F3 retains waveform");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "F1+F2+F3 retains histogram");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "F1+F2+F3 retains vectorscope");
  manager.wait_all();
  av_frame_free(&left);
  av_frame_free(&right);
}

void test_close_vectorscope_keeps_histogram_preview() {
  ScopesConfig config{};
  config.histogram = true;
  config.vectorscope = true;
  ScopeManager manager(config, true, 0, true);
  VideoFrameBufferPool pool;
  AVFrame* left = make_rgb48(pool, 64, 64, 30);
  AVFrame* right = make_rgb48(pool, 64, 64, 31);
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  check(manager.submit_native_hdr_waveform_async(left, right, ConversionFit::Stretch, 64, 64, 64, 64, {0, 0, 64, 64}, config.width / 2, config.height, left_key, right_key, 100.0F), "dual F1+F2 submit");
  for (int attempt = 0; attempt < 200; ++attempt) {
    const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    manager.poll_native_hdr_waveform_ready(left_key, right_key, false, now_us);
    manager.render_native_hdr_waveform_if_needed();
    if (manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram) && manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope)) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "histogram preview before close");
  check(!manager.request_toggle(ScopeWindow::Type::Vectorscope), "close vectorscope");
  check(manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Histogram), "histogram survives vectorscope close");
  check(!manager.native_hdr_scope_preview_retained(ScopeWindow::Type::Vectorscope), "closed vectorscope clears preview");
  manager.wait_all();
  av_frame_free(&left);
  av_frame_free(&right);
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
  poll_until_applied(manager, left_key, right_key);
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
    test_vectorscope_only_submits_f2_mask();
    test_no_worker_until_valid_submit();
    test_close_one_scope_while_paused_keeps_survivor_preview();
    test_close_vectorscope_keeps_histogram_preview();
    test_all_native_scopes_retained_together();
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