#include "hdr_output.h"
#include <cctype>
#include <stdexcept>
#include "sdl_display.h"
#include "string_utils.h"

namespace hdr_output {
namespace {

const char* native_hdr_backend_label(const std::string& renderer_name) {
  std::string lower = renderer_name;
  for (char& c : lower) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (lower.find("direct3d11") != std::string::npos) {
    return "Direct3D 11";
  }
  return lower.find("metal") != std::string::npos ? "Metal" : nullptr;
}

}  // namespace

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
        "Native HDR (--hdr) requires SDL_COLORSPACE_SRGB_LINEAR output; backend '%s' did not select linear HDR output.",
        status.renderer_name.c_str())};
  }
  if (!native_hdr_backend_label(status.renderer_name)) {
    throw std::runtime_error{string_sprintf(
        "Native HDR (--hdr) requires a D3D11 or Metal renderer; got '%s'.",
        status.renderer_name.c_str())};
  }
  if (!status.display_hdr_enabled) {
    throw std::runtime_error{
        "Native HDR (--hdr) requires HDR/EDR on the window's current display (SDL renderer, window, and display HDR must all be active)."};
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

  const char* backend = native_hdr_backend_label(status.renderer_name);
  std::string message = string_sprintf("[OUTPUT] Native HDR %s (%s, linear scRGB, FP16)", previous ? "restored" : "active", backend ? backend : status.renderer_name.c_str());
  message += status.hdr_headroom > 0.0F ? string_sprintf("\n[OUTPUT] HDR headroom: %.1f× SDR white", status.hdr_headroom) : "\n[OUTPUT] HDR headroom unavailable";
  if (!previous) {
    message += "\n[OUTPUT] FFmpeg tone mapping disabled";
  }
  return message;
}

}  // namespace hdr_output
