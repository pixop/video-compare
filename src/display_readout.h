#pragma once

#include "hdr_luminance_metrics.h"
#include <SDL3/SDL_rect.h>
#include <memory>
#include <string>

namespace display_readout {

// A null side represents canvas padding. Its coordinate label is still shown.
std::string hdr_pixels(const AVFrame* left, const AVFrame* right, int x, int y, const std::string& left_coord, const std::string& right_coord, hdr_color::ReferencePair levels);

// A crop shares the source buffer. Its first pixel is not an allocation to free.
using MetricCrop = std::unique_ptr<AVFrame, void (*)(AVFrame*)>;
MetricCrop crop_rgb_frame(const AVFrame* src, const SDL_Rect& roi, SDL_Rect& effective_roi);

std::string metrics(const AVFrame* left, const AVFrame* right, const SDL_Rect& roi, int width, int height, const std::string& psnr, const std::string& ssim, const std::string& vmaf);
std::string metrics(const AVFrame* left, const AVFrame* right, const SDL_Rect& roi, int width, int height, const hdr_luminance_metrics::PqLuminanceCompareResult& scores);

}  // namespace display_readout
