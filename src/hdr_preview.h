#pragma once

#include "hdr_difference.h"
#include <SDL3/SDL.h>

class RowWorkers;

namespace hdr_preview {

// The display surface may have less precision than the streaming texture.
SDL_PixelFormat texture_format(const SDL_PixelFormat* supported, bool linear_renderer);

struct Settings {
  SDL_PixelFormat format{SDL_PIXELFORMAT_ARGB8888};
  float exposure_ev{0.0F};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  bool difference{false};
  difference_view::Mode diff_mode{difference_view::Mode::LegacyAbs};
  bool luma_only{false};
};

// The first left_width pixels of the source ROI come from the left input.
// The destination starts at the first pixel of the locked texture rectangle.
void convert(const AVFrame& left, const AVFrame& right, const SDL_Rect& roi, int left_width, uint32_t* destination, int pitch_bytes, const Settings& settings, RowWorkers& workers);

}  // namespace hdr_preview
