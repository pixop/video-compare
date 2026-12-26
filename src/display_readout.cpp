#include "display_readout.h"
#include "ffmpeg.h"
#include "hdr_color.h"
#include "string_utils.h"
#include <algorithm>
#include <array>
#include <cmath>

extern "C" {
#include <libavutil/intreadwrite.h>
}

namespace display_readout {
namespace {

// Convert the nonlinear, full-range RGB48 samples before linearizing for nits.
// The converter retains the input matrix. RGB sources fall back to their gamut.
std::array<int, 3> to_yuv(const AVFrame& frame, int r, int g, int b) {
  int kr = 2126, kb = 722;  // BT.709
  if (frame.color_trc == AVCOL_TRC_SMPTE2084 || frame.color_trc == AVCOL_TRC_ARIB_STD_B67) {
    kr = 2627;
    kb = 593;  // BT.2020 non-constant luminance
  } else if (frame.colorspace == AVCOL_SPC_SMPTE170M || frame.colorspace == AVCOL_SPC_BT470BG ||
             ((frame.colorspace == AVCOL_SPC_RGB || frame.colorspace == AVCOL_SPC_UNSPECIFIED) && hdr_color::is_bt601_primaries(frame.color_primaries))) {
    kr = 2990;
    kb = 1140;  // BT.601
  }

  // Keep the unrounded luma for both color differences. Saturated primaries
  // can round to 65536 after adding the unsigned chroma midpoint.
  const int y = kr * r + (10000 - kr - kb) * g + kb * b;
  const auto chroma = [y](int sample, int k) {
    const int value = 32768 + static_cast<int>(std::lround((10000 * sample - y) / (2.0 * (10000 - k))));
    return std::max(0, std::min(value, 65535));
  };
  return {(y + 5000) / 10000, chroma(b, kb), chroma(r, kr)};
}

std::string pixel(const AVFrame& frame, int x, int y, float sdr_white_nits, hdr_color::HdrRgb48PixelPhotometry& photo) {
  if (frame.format != AV_PIX_FMT_RGB48LE) {
    return "n/a";
  }
  const auto* p = frame.data[0] + static_cast<ptrdiff_t>(y) * frame.linesize[0] + x * 6;
  const int r = AV_RL16(p), g = AV_RL16(p + 2), b = AV_RL16(p + 4);
  photo = hdr_color::hdr_rgb48_pixel_photometry(r, g, b, frame.color_trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, frame.color_primaries);
  if (!photo.valid) {
    return string_sprintf("RGB(%5d,%5d,%5d), YUV(n/a), n/a", r, g, b);
  }
  const auto yuv = to_yuv(frame, r, g, b);
  return string_sprintf("RGB(%5d,%5d,%5d), YUV(%5d,%5d,%5d), %.2f nits", r, g, b, yuv[0], yuv[1], yuv[2], photo.y_bt2020_nits);
}

}  // namespace

std::string hdr_pixels(const AVFrame* left, const AVFrame* right, int x, int y, const std::string& left_coord, const std::string& right_coord, float sdr_white_nits) {
  hdr_color::HdrRgb48PixelPhotometry left_photo{}, right_photo{};
  std::string line = "Left:  " + left_coord;
  if (left) {
    line += ", " + pixel(*left, x, y, sdr_white_nits, left_photo);
  }
  line += " - Right: " + right_coord;
  if (right) {
    line += ", " + pixel(*right, x, y, sdr_white_nits, right_photo);
  }
  if (left_photo.valid && right_photo.valid) {
    line += string_sprintf("  ΔY(%+.2f nits)", left_photo.y_bt2020_nits - right_photo.y_bt2020_nits);
  }
  return line;
}

std::string metrics(const AVFrame* left, const AVFrame* right, const SDL_Rect& roi, int width, int height, const std::string& psnr, const std::string& ssim, const std::string& vmaf) {
  std::string line = string_sprintf("Metrics: [%s|%s] PSNR(%s), SSIM(%s), VMAF(%s)", format_position(ffmpeg::pts_in_secs(left), false).c_str(), format_position(ffmpeg::pts_in_secs(right), false).c_str(),
                                    psnr.c_str(), ssim.c_str(), vmaf.c_str());
  if (roi.w < width || roi.h < height) {
    line += string_sprintf("  (%d,%d)-(%d,%d)", roi.x, roi.y, roi.x + roi.w - 1, roi.y + roi.h - 1);
  }
  return line;
}

std::string metrics(const AVFrame* left, const AVFrame* right, const SDL_Rect& roi, int width, int height, const hdr_luminance_metrics::PqLuminanceCompareResult& scores) {
  return metrics(left, right, roi, width, height, scores.psnr, scores.ssim, "n/a") + "  [PQ luminance]";
}

}  // namespace display_readout
