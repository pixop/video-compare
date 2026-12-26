#pragma once

#include "hdr_color.h"
#include <SDL3/SDL.h>
#include <cstdint>
#include <string>
#include <vector>

namespace hdr_output {

enum class Mode { Auto, Native, Sdr };

constexpr float kExposureLimit = 16.0F;
constexpr const char* kPreviewMessage = "[OUTPUT] HDR analysis active (tone-mapped SDR display)";

struct Options {
  Mode mode{Mode::Auto};
  float exposure_ev{0.0F};
};

struct Inputs {
  hdr_color::InputSettings left;
  std::vector<hdr_color::InputSettings> right;
};

struct NativeHdrStatus {
  bool output_hdr_capable{false};
  bool display_hdr_enabled{false};
  float sdl_sdr_white_level{1.0F};
  float hdr_headroom{0.0F};  // Zero means SDL did not report headroom.
  std::string renderer_name;

  bool display_output_may_clip() const { return !display_hdr_enabled; }
  // Strict native mode retains its clipping warning if HDR is lost after launch.
  bool use_native_texture(Mode mode) const {
    return output_hdr_capable && (mode == Mode::Native || (mode == Mode::Auto && display_hdr_enabled));
  }
};

// SDL multiplies the requested draw scale by the renderer SDR white point.
// Video and magnifier pixels already carry absolute scRGB levels. HUD draws
// use the default scale so they follow the user's SDR brightness setting.
inline float native_video_color_scale(float sdr_white_level) {
  return sdr_white_level > 0.0F ? 1.0F / sdr_white_level : 1.0F;
}

// SDL owns this write-only rectangle. Fill every pixel before unlocking.
// Only the main thread calls SDL. The synchronous row jobs may write pixels.
template <typename Pixel, typename Write>
bool try_write_texture(SDL_Texture* texture, const SDL_Rect& destination, Write write) {
  void* pixels = nullptr;
  int pitch = 0;
  if (!SDL_LockTexture(texture, &destination, &pixels, &pitch)) {
    return false;
  }
  struct Unlock {
    SDL_Texture* texture;
    ~Unlock() { SDL_UnlockTexture(texture); }
  } unlock{texture};
  write(static_cast<Pixel*>(pixels), pitch);
  return true;
}

constexpr const char* kNativeHdrDisplayInactiveWarning = "HDR/EDR disabled on current display. Highlights may clip.";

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

SDL_Renderer* create_renderer(SDL_Window* window, Mode mode, NativeHdrStatus& status);
NativeHdrStatus probe_native_hdr_after_renderer(SDL_Renderer* renderer, SDL_Window* window);
void require_viable_native_hdr_output(const NativeHdrStatus& status);
std::string format_native_hdr_output(const NativeHdrStatus& status, const NativeHdrStatus* previous = nullptr);
std::string format_hdr_headroom(float headroom);
std::string format_display_state(const NativeHdrStatus& status, const Options& options, const hdr_color::InputSettings& left, const hdr_color::InputSettings& right);

}  // namespace hdr_output
