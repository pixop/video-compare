#define SDL_MAIN_HANDLED
#include "frame_metadata.h"
#include "scope_manager.h"
#include "video_frame_buffer_pool.h"
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace {
void check(const bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

AVFrame* make_rgb48(VideoFrameBufferPool& pool, const int w, const int h, const int64_t pts) {
  AVFrame* frame = av_frame_alloc();
  pool.allocate(frame, w, h, AV_PIX_FMT_RGB48LE);
  frame->pts = pts;
  frame->color_trc = AVCOL_TRC_SMPTE2084;
  frame->color_primaries = AVCOL_PRI_BT2020;
  FrameMetadata::set_filter_generation(frame, 0);
  FrameMetadata::set_key(frame, FrameMetadata::make_frame_key(frame));
  return frame;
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
    test_native_hdr_without_waveform_scope();
    test_no_worker_until_valid_submit();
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