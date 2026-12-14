#include "hdr_vectorscope_projection.h"

#include <cstdint>

namespace hdr_vectorscope::projection {

constexpr float kInv65535 = 1.0F / 65535.0F;
constexpr float kCbScale = 1.8814F;
constexpr float kCrScale = 1.4746F;
constexpr int kGridSize = 257;
constexpr float kAxisMin = -0.5F;
constexpr float kAxisMax = 0.5F;

inline int lround_half(const float value) {
  if (value >= 0.0F) {
    return static_cast<int>(__builtin_floorf(value + 0.5F));
  }
  return static_cast<int>(__builtin_ceilf(value - 0.5F));
}

inline int quant_axis(const float axis_value) {
  const float t = (axis_value - kAxisMin) / (kAxisMax - kAxisMin) * static_cast<float>(kGridSize - 1);
  int bin = lround_half(t);
  if (bin < 0) {
    bin = 0;
  } else if (bin >= kGridSize) {
    bin = kGridSize - 1;
  }
  return bin;
}

#if defined(__GNUC__)
__attribute__((simd))
#endif
int project_rgb48_native_flat_index(const uint16_t r, const uint16_t g, const uint16_t b) {
  const float rf = static_cast<float>(r) * kInv65535;
  const float gf = static_cast<float>(g) * kInv65535;
  const float bf = static_cast<float>(b) * kInv65535;
  const float y = 0.2627F * rf + 0.6780F * gf + 0.0593F * bf;
  return quant_axis((bf - y) / kCbScale) + quant_axis((rf - y) / kCrScale) * kGridSize;
}

int rgb48_native_flat_index(const uint16_t r, const uint16_t g, const uint16_t b) {
  return project_rgb48_native_flat_index(r, g, b);
}

void rgb48_native_indices_batch(const uint16_t* pixel, const int count, int* indices_out) {
  for (int i = 0; i < count; ++i) {
    const int j = i * 3;
    indices_out[i] = project_rgb48_native_flat_index(pixel[j], pixel[j + 1], pixel[j + 2]);
  }
}

}  // namespace hdr_vectorscope::projection