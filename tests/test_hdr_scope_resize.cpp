#define SDL_MAIN_HANDLED
#include "scope_window.h"
#include "hdr_scope_waveform_result.h"
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace {
void check(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void check_trace(SDL_Renderer* renderer) {
  SDL_Surface* pixels = SDL_RenderReadPixels(renderer, nullptr);
  check(pixels != nullptr, "read scope renderer");
  Uint8 r = 0, g = 0, b = 0;
  const bool ok = SDL_ReadSurfacePixel(pixels, pixels->w / 4, pixels->h / 2, &r, &g, &b, nullptr);
  SDL_DestroySurface(pixels);
  check(ok && r == 153 && g == 153 && b == 153, "resize/expose lost the waveform texture");
}

void test_resize() {
  ScopeWindow scope{ScopeWindow::Type::Waveform, 160, 100, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 100});
  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  check(renderer != nullptr, "get scope renderer");
  hdr_scope_job::NativeHdrWaveformResult bitmap;
  bitmap.ok = true;
  bitmap.width = 320;
  bitmap.height = 100;
  bitmap.rgb.assign(320 * 100 * 3, 153);
  scope.apply_native_hdr_waveform_result(std::move(bitmap));
  scope.render();
  check_trace(renderer);

  for (const auto type : {SDL_EVENT_WINDOW_RESIZED, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, SDL_EVENT_WINDOW_EXPOSED}) {
    SDL_Event event{};
    event.type = type;
    event.window.windowID = scope.window_id();
    if (type != SDL_EVENT_WINDOW_EXPOSED) {
      event.window.data1 = type == SDL_EVENT_WINDOW_RESIZED ? 412 : 528;
      event.window.data2 = type == SDL_EVENT_WINDOW_RESIZED ? 146 : 178;
      check(SDL_SetWindowSize(window, event.window.data1, event.window.data2), "resize scope window");
      SDL_PumpEvents();
    }
    check(scope.handle_event(event), "scope should consume resize/expose");
    check(scope.native_hdr_should_present(), "scope should request repaint");
    check(!scope.consume_refresh_request(), "resize must not invalidate the HDR waveform job");
    scope.render();
    check_trace(renderer);
    check(!scope.native_hdr_should_present(), "scope should stop repainting when clean");
  }
}
}  // namespace

int main() {
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
  SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "SDL init: %s\n", SDL_GetError());
    return EXIT_FAILURE;
  }
  int result = EXIT_SUCCESS;
  try {
    test_resize();
    std::puts("test_hdr_scope_resize: OK");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    result = EXIT_FAILURE;
  }
  SDL_Quit();
  return result;
}
