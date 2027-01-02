#pragma once

#include <SDL3/SDL_rect.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace hdr_native_upload_staging {

constexpr int kFp16RgbaChannels = 4;

inline bool roi_tight_staging_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("VIDEO_COMPARE_HDR_ROI_STAGING");

    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();

  return enabled;
}

inline size_t fp16_staging_element_count(int canvas_w, int canvas_h, const SDL_Rect& roi, bool tight_roi) {
  if (tight_roi) {
    return static_cast<size_t>(roi.w) * static_cast<size_t>(roi.h) * static_cast<size_t>(kFp16RgbaChannels);
  }

  return static_cast<size_t>(canvas_w) * static_cast<size_t>(canvas_h) * static_cast<size_t>(kFp16RgbaChannels);
}

inline int fp16_staging_pitch_bytes(int canvas_w, const SDL_Rect& roi, bool tight_roi) {
  const int width = tight_roi ? roi.w : canvas_w;

  return width * kFp16RgbaChannels * static_cast<int>(sizeof(uint16_t));
}

// Element offset from buffer base to the first ROI pixel (uint16_t RGBA lanes).
inline size_t fp16_texture_element_offset(int canvas_w, const SDL_Rect& roi, bool tight_roi) {
  if (tight_roi) {
    return 0;
  }

  return (static_cast<size_t>(roi.y) * static_cast<size_t>(canvas_w) + static_cast<size_t>(roi.x)) * static_cast<size_t>(kFp16RgbaChannels);
}

}  // namespace hdr_native_upload_staging