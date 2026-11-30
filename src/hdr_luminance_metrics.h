#pragma once

#include "conversion_geometry.h"
#include "hdr_color.h"
#include <SDL3/SDL_rect.h>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace hdr_luminance_metrics {

// Match Display::compute_ssim (8x8 block, stride 4); fail closed below this size.
constexpr int kSsimBlockSize = 8;
constexpr int kSsimBlockOverlap = 4;
constexpr int kMinAxisForSsim = kSsimBlockSize;

constexpr int kMaxMetricWidth = 1920;
constexpr int kMaxMetricHeight = 1080;

// BT.2020 linear Y (nits) then ST.2084 PQ signal in [0, 1] (shared metric domain for SDR, PQ and HLG inputs).
float pq_encoded_luminance_from_rgb48(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits, AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED);

struct MetricSampleGrid {
  int out_width{0};
  int out_height{0};
  int stride_x{1};
  int stride_y{1};
};

MetricSampleGrid choose_sample_grid(int width, int height);

bool build_pq_luminance_plane(const AVFrame& frame, int crop_width, int crop_height, const MetricSampleGrid& grid, std::vector<float>& plane, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

std::string pq_luminance_psnr(const float* left, const float* right, int width, int height);
std::string pq_luminance_ssim(const float* left, const float* right, int width, int height);

struct PqLuminanceCompareResult {
  bool ok{false};
  std::string psnr;
  std::string ssim;
  std::string error;
  int sample_width{0};
  int sample_height{0};
};

PqLuminanceCompareResult compare_rgb48_crops(const AVFrame& left, const AVFrame& right, int crop_width, int crop_height, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

// Intersect ROI with native-fit content on both sides (canvas coordinates).
SDL_Rect intersect_native_valid_metrics_roi(ConversionFit fit, int canvas_width, int canvas_height, int left_content_w, int left_content_h, int right_content_w, int right_content_h, const SDL_Rect& roi);

}  // namespace hdr_luminance_metrics