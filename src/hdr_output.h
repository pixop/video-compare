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

struct NativeHdrInactiveWarningLayout {
  float text_x{0.f};
  float text_y{0.f};
  float fill_x{0.f};
  float fill_y{0.f};
  float fill_w{0.f};
  float fill_h{0.f};
};

inline NativeHdrInactiveWarningLayout layout_inactive_display_warning(const int drawable_width, const int label_width, const int label_height, const int horizontal_margin = 16,
                                                                     const float pad = 4.0F) {
  NativeHdrInactiveWarningLayout layout;
  layout.text_x = static_cast<float>(drawable_width / 2 - label_width / 2);
  layout.text_y = pad + 2.0F;
  layout.fill_x = layout.text_x - pad;
  layout.fill_y = pad;
  layout.fill_w = static_cast<float>(label_width) + 2.0F * pad;
  layout.fill_h = static_cast<float>(label_height) + 2.0F * pad;
  (void)horizontal_margin;
  return layout;
}

NativeHdrStatus probe_native_hdr_after_renderer(SDL_Renderer* renderer, SDL_Window* window);
void require_viable_native_hdr_output(const NativeHdrStatus& status);

}  // namespace hdr_output
