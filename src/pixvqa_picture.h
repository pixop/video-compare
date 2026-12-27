#pragma once

#include <SDL3/SDL_rect.h>
#include "conversion_geometry.h"
#include "hdr_color.h"
#include "pixvqa/fipc_frame.hpp"

struct AVFrame;

namespace pixvqa_ipc {

inline bool vmaf_geometry(int w, int h) {
  return (w == 1920 && h == 1080) || (w == 3840 && h == 2160);
}

// The frame is already converted and gain-adjusted. A null visible crop
// requests the side's entire valid picture for future no-reference scoring.
fipc::Picture describe_picture(const AVFrame& frame, ConversionFit fit, const hdr_color::InputSettings& settings,
                               const SDL_Rect* visible);

}  // namespace pixvqa_ipc
