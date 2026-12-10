#pragma once

#include <SDL3/SDL.h>
#include <string>

namespace hdr_output {

struct NativeHdrStatus {
  bool output_hdr_capable{false};
  bool display_hdr_enabled{false};
  float sdl_sdr_white_level{1.0F};
  float hdr_headroom{1.0F};
  std::string renderer_name;

  bool display_output_may_clip() const { return !display_hdr_enabled; }
};

constexpr const char* kNativeHdrDisplayInactiveWarning = "HDR/EDR disabled on current display; output may clip";

NativeHdrStatus probe_native_hdr_after_renderer(SDL_Renderer* renderer, SDL_Window* window);
void require_viable_native_hdr_output(const NativeHdrStatus& status);

}  // namespace hdr_output
