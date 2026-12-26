#include "hdr_output.h"
#include <cctype>
#include <memory>
#include <stdexcept>
#include "sdl_display.h"
#include "string_utils.h"

namespace hdr_output {
namespace {

bool renderer_is_supported_native_hdr_backend(const std::string& renderer_name) {
  std::string lower = renderer_name;
  for (char& c : lower) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return lower.find("direct3d11") != std::string::npos || lower.find("metal") != std::string::npos;
}

bool has_native_driver() {
  const int count = SDL_GetNumRenderDrivers();
  for (int i = 0; i < count; ++i) {
    const auto* name = SDL_GetRenderDriver(i);
    if (name && renderer_is_supported_native_hdr_backend(name)) {
      return true;
    }
  }
  return false;
}

SDL_Renderer* create_with_colorspace(SDL_Window* window, SDL_Colorspace space) {
  const auto props = SDL_CreateProperties();
  if (!props) {
    throw std::runtime_error(std::string("SDL renderer properties - ") + SDL_GetError());
  }
  SDL_SetPointerProperty(props, SDL_PROP_RENDERER_CREATE_WINDOW_POINTER, window);
  SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_PRESENT_VSYNC_NUMBER, 1);
  SDL_SetNumberProperty(props, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER, space);
  auto* renderer = SDL_CreateRendererWithProperties(props);
  SDL_DestroyProperties(props);
  return renderer;
}

}  // namespace

SDL_Renderer* create_renderer(SDL_Window* window, Mode mode, NativeHdrStatus& status) {
  status = {};
  if (mode == Mode::Native || (mode == Mode::Auto && has_native_driver())) {
    std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> linear(create_with_colorspace(window, SDL_COLORSPACE_SRGB_LINEAR), SDL_DestroyRenderer);
    if (!linear && mode == Mode::Native) {
      throw std::runtime_error(std::string("--hdr-output native requires HDR output on Direct3D 11 or Metal. ") + SDL_GetError());
    }
    const auto probe = probe_native_hdr_after_renderer(linear.get(), window);
    if (mode == Mode::Native) {
      require_viable_native_hdr_output(probe);
    }
    // Keep a capable linear renderer even on an SDR screen. It can present
    // sRGB textures now and switch to FP16 on a later display change.
    if (probe.output_hdr_capable && renderer_is_supported_native_hdr_backend(probe.renderer_name) && probe.sdl_sdr_white_level > 0.0F) {
      status = probe;
      return linear.release();
    }
  }
  return create_with_colorspace(window, SDL_COLORSPACE_SRGB);
}

NativeHdrStatus probe_native_hdr_after_renderer(SDL_Renderer* renderer, SDL_Window* window) {
  NativeHdrStatus status;
  if (renderer == nullptr) {
    return status;
  }

  const SDL_PropertiesID renderer_props = SDL_GetRendererProperties(renderer);
  status.renderer_name = SDL_GetStringProperty(renderer_props, SDL_PROP_RENDERER_NAME_STRING, "unknown");
  status.output_hdr_capable = SDL_GetNumberProperty(renderer_props, SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) == SDL_COLORSPACE_SRGB_LINEAR;
  status.sdl_sdr_white_level = SDL_GetFloatProperty(renderer_props, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.0F);
  status.hdr_headroom = SDL_GetFloatProperty(renderer_props, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 0.0F);

  bool renderer_hdr = SDL_GetBooleanProperty(renderer_props, SDL_PROP_RENDERER_HDR_ENABLED_BOOLEAN, false);
  bool window_hdr = false;
  bool display_hdr = false;

  if (window != nullptr) {
    const SDL_PropertiesID window_props = SDL_GetWindowProperties(window);
    window_hdr = SDL_GetBooleanProperty(window_props, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
    const SDL_DisplayID display_id = SDL_GetDisplayForWindow(window);
    if (display_id != 0) {
      const SDL_PropertiesID display_props = SDL_GetDisplayProperties(display_id);
      display_hdr = SDL_GetBooleanProperty(display_props, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
    }
  }

  status.display_hdr_enabled = renderer_hdr && window_hdr && display_hdr;
  return status;
}

void require_viable_native_hdr_output(const NativeHdrStatus& status) {
  if (!status.output_hdr_capable) {
    throw std::runtime_error{string_sprintf(
        "--hdr-output native requires linear HDR output. Backend '%s' did not select it.",
        status.renderer_name.c_str())};
  }
  if (!renderer_is_supported_native_hdr_backend(status.renderer_name)) {
    throw std::runtime_error{string_sprintf(
        "--hdr-output native requires Direct3D 11 or Metal. SDL selected '%s'.",
        status.renderer_name.c_str())};
  }
  if (!status.display_hdr_enabled) {
    throw std::runtime_error{
        "--hdr-output native requires active HDR/EDR on the current display."};
  }
  if (status.sdl_sdr_white_level <= 0.0F) {
    throw std::runtime_error{"Native HDR: invalid SDL SDR white level"};
  }
}

std::string format_native_hdr_output(const NativeHdrStatus& status, const NativeHdrStatus* previous) {
  // SDL can send several events for a display move, or adjust EDR headroom
  // continuously. Only announce startup and changes in HDR availability.
  if (previous && previous->display_hdr_enabled == status.display_hdr_enabled) {
    return {};
  }
  if (!status.display_hdr_enabled) {
    return std::string("[OUTPUT] WARNING: ") + kNativeHdrDisplayInactiveWarning;
  }

  return previous ? "[OUTPUT] Native HDR restored" : "[OUTPUT] Native HDR active";
}

std::string format_hdr_headroom(float headroom) {
  return headroom > 0.0F ? string_sprintf("%.1f× SDR white", headroom) : "unavailable";
}

std::string format_display_state(const NativeHdrStatus& status, const Options& options, const hdr_color::InputSettings& left, const hdr_color::InputSettings& right) {
  std::string state;
  if (status.use_native_texture(options.mode)) {
    state = "hdr_output=native headroom=";
    if (!status.display_hdr_enabled) {
      state += "unavailable hdr_active=false";
    } else {
      state += status.hdr_headroom > 0.0F ? string_sprintf("%.1fx", status.hdr_headroom) : "unavailable";
    }
  } else {
    state = string_sprintf("hdr_output=sdr exposure=%.7gEV", options.exposure_ev);
  }
  const auto pair = [](float a, float b) { return a == b ? string_sprintf("%.6g", a) : string_sprintf("%.6g:%.6g", a, b); };
  return state + string_sprintf(" gain_left=%.7g gain_right=%.7g", left.gain, right.gain) + " sdr_white=" + pair(left.levels.sdr_white_nits, right.levels.sdr_white_nits) +
         " hlg_peak=" + pair(left.levels.hlg.peak_nits(), right.levels.hlg.peak_nits()) + " hlg_gamma=" + pair(left.levels.hlg.system_gamma(), right.levels.hlg.system_gamma());
}

}  // namespace hdr_output
