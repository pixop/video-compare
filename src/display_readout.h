#pragma once

#include "hdr_luminance_metrics.h"
#include <string>

namespace display_readout {

// A null side represents canvas padding. Its coordinate label is still shown.
std::string hdr_pixels(const AVFrame* left, const AVFrame* right, int x, int y, const std::string& left_coord, const std::string& right_coord, float sdr_white_nits);

std::string metrics(const AVFrame* left, const AVFrame* right, const SDL_Rect& roi, int width, int height, const std::string& psnr, const std::string& ssim, const std::string& vmaf);
std::string metrics(const AVFrame* left, const AVFrame* right, const SDL_Rect& roi, int width, int height, const hdr_luminance_metrics::PqLuminanceCompareResult& scores);

}  // namespace display_readout
