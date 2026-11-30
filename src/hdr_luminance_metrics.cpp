#include "hdr_luminance_metrics.h"
#include "conversion_geometry.h"
#include "hdr_color.h"
#include "hdr_metadata.h"
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <SDL3/SDL_rect.h>

namespace hdr_luminance_metrics {
namespace {

SDL_Rect intersect_rects(const SDL_Rect& a, const SDL_Rect& b) {
  const int x0 = std::max(a.x, b.x);
  const int y0 = std::max(a.y, b.y);
  const int x1 = std::min(a.x + a.w, b.x + b.w);
  const int y1 = std::min(a.y + a.h, b.y + b.h);
  if (x1 <= x0 || y1 <= y0) {
    return {0, 0, 0, 0};
  }
  return {x0, y0, x1 - x0, y1 - y0};
}

SDL_Rect content_rect_to_sdl(const ContentRect& rect) {
  return {rect.x, rect.y, rect.width, rect.height};
}

float ssim_block(const float* left_plane, const float* right_plane, const int width, const int x_offset, const int y_offset, const int block_size) {
  const int block_elements = block_size * block_size;

  auto compute_mean = [&](const float* plane) {
    float sum = 0.0F;
    for (int y = y_offset; y < (y_offset + block_size); ++y) {
      const float* row = plane + y * width + x_offset;
      for (int x = 0; x < block_size; ++x) {
        sum += *(row++);
      }
    }
    return sum / static_cast<float>(block_elements);
  };

  const float mean1 = compute_mean(left_plane);
  const float mean2 = compute_mean(right_plane);

  float sum_var1 = 0.0F;
  float sum_var2 = 0.0F;
  float sum_covar = 0.0F;

  for (int y = y_offset; y < (y_offset + block_size); ++y) {
    const float* row1 = left_plane + y * width + x_offset;
    const float* row2 = right_plane + y * width + x_offset;
    for (int x = 0; x < block_size; ++x) {
      const float diff1 = *(row1++) - mean1;
      const float diff2 = *(row2++) - mean2;
      sum_var1 += diff1 * diff1;
      sum_var2 += diff2 * diff2;
      sum_covar += diff1 * diff2;
    }
  }

  const float variance1 = sum_var1 / static_cast<float>(block_elements);
  const float variance2 = sum_var2 / static_cast<float>(block_elements);
  const float covariance = sum_covar / static_cast<float>(block_elements);
  const float geomtric_mean_variance12 = std::sqrt(variance1 * variance2);

  static constexpr float k1 = 0.01F;
  static constexpr float k2 = 0.03F;
  static constexpr float c1 = k1 * k1;
  static constexpr float c2 = k2 * k2;
  static constexpr float c3 = c2 / 2.0F;

  const float luminance = (2.0F * mean1 * mean2 + c1) / (mean1 * mean1 + mean2 * mean2 + c1);
  const float contrast = (2.0F * geomtric_mean_variance12 + c2) / (variance1 + variance2 + c2);
  const float structure = (covariance + c3) / (geomtric_mean_variance12 + c3);

  return luminance * contrast * structure;
}

}  // namespace

float pq_encoded_luminance_from_rgb48(const uint16_t r, const uint16_t g, const uint16_t b, const AVColorTransferCharacteristic trc, const float sdr_white_nits, const AVColorPrimaries primaries) {
  const hdr_color::HdrRgb48PixelPhotometry photo = hdr_color::hdr_rgb48_pixel_photometry(r, g, b, trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, primaries);
  if (!photo.valid) {
    return 0.0F;
  }
  const float pq = hdr_color::linear_nits_to_pq_signal(photo.y_bt2020_nits);
  return std::min(1.0F, std::max(0.0F, pq));
}

MetricSampleGrid choose_sample_grid(const int width, const int height) {
  MetricSampleGrid grid;
  if (width <= 0 || height <= 0) {
    return grid;
  }
  grid.stride_x = std::max(1, (width + kMaxMetricWidth - 1) / kMaxMetricWidth);
  grid.stride_y = std::max(1, (height + kMaxMetricHeight - 1) / kMaxMetricHeight);
  grid.out_width = (width + grid.stride_x - 1) / grid.stride_x;
  grid.out_height = (height + grid.stride_y - 1) / grid.stride_y;
  return grid;
}

bool build_pq_luminance_plane(const AVFrame& frame, const int crop_width, const int crop_height, const MetricSampleGrid& grid, std::vector<float>& plane, const float sdr_white_nits) {
  if (frame.format != AV_PIX_FMT_RGB48LE || crop_width <= 0 || crop_height <= 0 || grid.out_width <= 0 || grid.out_height <= 0) {
    return false;
  }
  const AVColorTransferCharacteristic trc =
      hdr_metadata::is_native_comparison_transfer(frame.color_trc) ? frame.color_trc : AVCOL_TRC_UNSPECIFIED;
  if (!hdr_metadata::is_native_comparison_transfer(trc)) {
    return false;
  }

  plane.assign(static_cast<size_t>(grid.out_width) * static_cast<size_t>(grid.out_height), 0.0F);
  const uint8_t* base = frame.data[0];
  const int linesize = frame.linesize[0];

  for (int oy = 0; oy < grid.out_height; ++oy) {
    const int sy = std::min(crop_height - 1, oy * grid.stride_y);
    const uint16_t* row = reinterpret_cast<const uint16_t*>(base + static_cast<ptrdiff_t>(sy) * linesize);
    for (int ox = 0; ox < grid.out_width; ++ox) {
      const int sx = std::min(crop_width - 1, ox * grid.stride_x);
      const uint16_t* px = row + sx * 3;
      plane[static_cast<size_t>(oy) * static_cast<size_t>(grid.out_width) + static_cast<size_t>(ox)] =
          pq_encoded_luminance_from_rgb48(px[0], px[1], px[2], trc, sdr_white_nits, frame.color_primaries);
    }
  }
  return true;
}

std::string pq_luminance_psnr(const float* left, const float* right, const int width, const int height) {
  if (left == nullptr || right == nullptr || width <= 0 || height <= 0) {
    return "n/a";
  }

  double mse = 0.0;
  const int count = width * height;
  for (int i = 0; i < count; ++i) {
    const double diff = static_cast<double>(left[i]) - static_cast<double>(right[i]);
    mse += diff * diff;
  }
  mse /= static_cast<double>(count);

  if (mse == 0.0) {
    return "inf";
  }

  // Peak PQ signal is normalized to 1.0.
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.3f", -10.0F * std::log10(static_cast<float>(mse)));
  return std::string(buf);
}

std::string pq_luminance_ssim(const float* left, const float* right, const int width, const int height) {
  if (left == nullptr || right == nullptr || width < kMinAxisForSsim || height < kMinAxisForSsim) {
    return "n/a";
  }

  float ssim_sum = 0.0F;
  int count = 0;
  for (int y = 0; y < height - (kSsimBlockSize - 1); y += kSsimBlockSize - kSsimBlockOverlap) {
    for (int x = 0; x < width - (kSsimBlockSize - 1); count++, x += kSsimBlockSize - kSsimBlockOverlap) {
      ssim_sum += ssim_block(left, right, width, x, y, kSsimBlockSize);
    }
  }

  if (count == 0) {
    return "n/a";
  }

  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.5f", ssim_sum / static_cast<float>(count));
  return std::string(buf);
}

PqLuminanceCompareResult compare_rgb48_crops(const AVFrame& left, const AVFrame& right, const int crop_width, const int crop_height, const float sdr_white_nits) {
  PqLuminanceCompareResult result;

  if (left.format != AV_PIX_FMT_RGB48LE || right.format != AV_PIX_FMT_RGB48LE) {
    result.error = "native HDR metrics require RGB48LE";
    return result;
  }
  if (!hdr_metadata::is_native_comparison_transfer(left.color_trc) || !hdr_metadata::is_native_comparison_transfer(right.color_trc)) {
    result.error = "native HDR metrics require BT.601/BT.709 SDR, sRGB, PQ, or HLG";
    return result;
  }
  // Build each side using its own transfer before comparing in the shared PQ(Y) domain.
  const MetricSampleGrid grid = choose_sample_grid(crop_width, crop_height);
  if (grid.out_width <= 0 || grid.out_height <= 0) {
    result.error = "empty metrics sample grid";
    return result;
  }

  std::vector<float> left_plane;
  std::vector<float> right_plane;
  if (!build_pq_luminance_plane(left, crop_width, crop_height, grid, left_plane, sdr_white_nits) || !build_pq_luminance_plane(right, crop_width, crop_height, grid, right_plane, sdr_white_nits)) {
    result.error = "could not build PQ luminance planes";
    return result;
  }

  result.sample_width = grid.out_width;
  result.sample_height = grid.out_height;
  result.psnr = pq_luminance_psnr(left_plane.data(), right_plane.data(), grid.out_width, grid.out_height);
  result.ssim = pq_luminance_ssim(left_plane.data(), right_plane.data(), grid.out_width, grid.out_height);
  result.ok = true;
  return result;
}

SDL_Rect intersect_native_valid_metrics_roi(const ConversionFit fit, const int canvas_width, const int canvas_height, const int left_content_w, const int left_content_h, const int right_content_w,
                                              const int right_content_h, const SDL_Rect& roi) {
  if (roi.w <= 0 || roi.h <= 0) {
    return {0, 0, 0, 0};
  }
  if (fit != ConversionFit::Native) {
    return roi;
  }
  const ContentRect left_content = content_rect_in_canvas(fit, canvas_width, canvas_height, left_content_w, left_content_h);
  const ContentRect right_content = content_rect_in_canvas(fit, canvas_width, canvas_height, right_content_w, right_content_h);
  SDL_Rect valid = intersect_rects(roi, content_rect_to_sdl(left_content));
  valid = intersect_rects(valid, content_rect_to_sdl(right_content));
  return valid;
}

}  // namespace hdr_luminance_metrics