#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "hdr_output.h"
#include "hud_text_cache.h"
#include "source_code_pro_regular_ttf.h"

static bool check(const bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", message);
    return false;
  }
  return true;
}

int main() {
  SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
  SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_OVERRIDE);
  if (!SDL_Init(SDL_INIT_VIDEO) || !TTF_Init()) {
    std::fprintf(stderr, "SDL initialization failed: %s\n", SDL_GetError());
    return EXIT_FAILURE;
  }

  hdr_output::NativeHdrStatus active;
  active.display_hdr_enabled = true;
  active.output_hdr_capable = true;
  active.renderer_name = "metal";
  active.hdr_headroom = 4.0F;
  if (!check(!active.display_output_may_clip(), "HDR-active display must not show clip warning")) {
    return EXIT_FAILURE;
  }
  hdr_output::NativeHdrStatus inactive;
  inactive.display_hdr_enabled = false;
  if (!check(inactive.display_output_may_clip(), "HDR-inactive display must request clip warning")) {
    return EXIT_FAILURE;
  }

  const std::string startup = "[OUTPUT] Native HDR active (Metal, linear scRGB, FP16)\n"
                              "[OUTPUT] HDR headroom: 4.0× SDR white\n"
                              "[OUTPUT] FFmpeg tone mapping disabled";
  if (!check(hdr_output::format_native_hdr_output(active) == startup, "startup must describe the validated output once") ||
      !check(hdr_output::format_native_hdr_output(inactive, &active) == std::string("[OUTPUT] WARNING: ") + hdr_output::kNativeHdrDisplayInactiveWarning, "report HDR loss") ||
      !check(hdr_output::format_native_hdr_output(inactive, &inactive).empty(), "repeated inactive events must stay quiet")) {
    return EXIT_FAILURE;
  }

  auto updated = active;
  updated.hdr_headroom = 2.5F;
  if (!check(hdr_output::format_native_hdr_output(updated, &active).empty(), "changing headroom alone must not spam the console") ||
      !check(hdr_output::format_native_hdr_output(updated, &inactive) == "[OUTPUT] Native HDR restored (Metal, linear scRGB, FP16)\n[OUTPUT] HDR headroom: 2.5× SDR white",
             "restoration must report current headroom without repeating startup details")) {
    return EXIT_FAILURE;
  }
  updated.renderer_name = "direct3d11";
  updated.hdr_headroom = 0.0F;
  if (!check(hdr_output::format_native_hdr_output(updated, &inactive) == "[OUTPUT] Native HDR restored (Direct3D 11, linear scRGB, FP16)\n[OUTPUT] HDR headroom unavailable",
             "missing headroom must not be reported as a measurement")) {
    return EXIT_FAILURE;
  }

  const hdr_output::NativeHdrInactiveWarningLayout centered = hdr_output::layout_inactive_display_warning(800, 220, 48);
  if (!check(centered.text_x == 290.f && centered.fill_w == 228.f, "warning layout must center label with padding")) {
    return EXIT_FAILURE;
  }

  SDL_IOStream* io1 = SDL_IOFromConstMem(SOURCE_CODE_PRO_REGULAR_TTF, SOURCE_CODE_PRO_REGULAR_TTF_LEN);
  SDL_IOStream* io2 = SDL_IOFromConstMem(SOURCE_CODE_PRO_REGULAR_TTF, SOURCE_CODE_PRO_REGULAR_TTF_LEN);
  TTF_Font* small_font = TTF_OpenFontIO(io1, true, 16.f);
  TTF_Font* big_font = TTF_OpenFontIO(io2, true, 24.f);
  SDL_Surface* canvas = SDL_CreateSurface(320, 160, SDL_PIXELFORMAT_ARGB8888);
  SDL_Renderer* renderer = canvas != nullptr ? SDL_CreateSoftwareRenderer(canvas) : nullptr;
  if (!small_font || !big_font || !renderer) {
    std::fprintf(stderr, "Font or renderer initialization failed: %s\n", SDL_GetError());
    return EXIT_FAILURE;
  }

  static constexpr int NARROW_WRAP = 200;
  static constexpr SDL_Color TEXT_COLOR{255, 255, 192, 0};
  HudTextCache warning_cache;
  warning_cache.update(renderer, big_font, hdr_output::kNativeHdrDisplayInactiveWarning, TEXT_COLOR, NARROW_WRAP);
  if (!check(warning_cache.texture() != nullptr, "wrapped HDR warning texture must build")) {
    return EXIT_FAILURE;
  }
  if (!check(warning_cache.width() <= NARROW_WRAP, "wrapped warning must fit narrow drawable width")) {
    return EXIT_FAILURE;
  }
  if (!check(warning_cache.height() > TTF_GetFontHeight(big_font), "wrapped warning must use multiple lines when needed")) {
    return EXIT_FAILURE;
  }

  const SDL_Texture* stable = warning_cache.texture();
  warning_cache.update(renderer, big_font, hdr_output::kNativeHdrDisplayInactiveWarning, TEXT_COLOR, NARROW_WRAP);
  if (!check(warning_cache.texture() == stable, "unchanged wrapped warning must reuse cached texture")) {
    return EXIT_FAILURE;
  }

  warning_cache.clear();
  if (!check(warning_cache.texture() == nullptr, "device-reset style clear must drop warning texture")) {
    return EXIT_FAILURE;
  }
  warning_cache.update(renderer, big_font, hdr_output::kNativeHdrDisplayInactiveWarning, TEXT_COLOR, NARROW_WRAP);
  if (!check(warning_cache.texture() != nullptr, "warning texture must rebuild after clear")) {
    return EXIT_FAILURE;
  }

  warning_cache.clear();
  warning_cache.update(renderer, small_font, hdr_output::kNativeHdrDisplayInactiveWarning, TEXT_COLOR, NARROW_WRAP);
  if (!check(warning_cache.texture() != nullptr, "font change must rebuild warning texture")) {
    return EXIT_FAILURE;
  }

  SDL_DestroyRenderer(renderer);
  SDL_DestroySurface(canvas);
  TTF_CloseFont(small_font);
  TTF_CloseFont(big_font);
  TTF_Quit();
  SDL_Quit();
  std::puts("PASS HDR native display warning cache and display_output_may_clip");
  return EXIT_SUCCESS;
}