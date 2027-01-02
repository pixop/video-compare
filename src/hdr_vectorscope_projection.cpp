#include "hdr_vectorscope_projection.h"

#include <algorithm>

namespace hdr_vectorscope {
namespace projection {

namespace {

constexpr int kGridSize = 257;
constexpr int kBatchSize = 128;
constexpr double kCbBinsPerNumerator = 256.0 / (18814 * 65535);
constexpr double kCrBinsPerNumerator = 256.0 / (14746 * 65535);

inline int project_rgb48(const double r, const double g, const double b) {
  // BT.2100 Table 6, with the luma coefficients scaled to integers.
  const double y = 2627.0 * r + 6780.0 * g + 593.0 * b;

  // Each biased coordinate is 128.5 + 256*N/D, with integer N and D = 2*odd.
  // Its numerator over D is odd, so it is at least 1/D (> 8e-10) from any
  // integer. Binary64 arithmetic stays well inside this gap, even with
  // fast-math reassociation of these bounded terms. The coordinates are in
  // [0.5, 256.5], so truncation gives the exact nearest bin without clamping.
  const int cb = static_cast<int>(128.5 + (10000.0 * b - y) * kCbBinsPerNumerator);
  const int cr = static_cast<int>(128.5 + (10000.0 * r - y) * kCrBinsPerNumerator);

  return cb + cr * kGridSize;
}

}  // namespace

int rgb48_native_flat_index(const uint16_t r, const uint16_t g, const uint16_t b) {
  return project_rgb48(r, g, b);
}

void rgb48_native_indices_batch(const uint16_t* pixel, const int count, int* indices_out) {
  for (int offset = 0; offset < count;) {
    const int batch = std::min(count - offset, kBatchSize);

    // Every RGB48 code is exact in float. Unpack first so GCC can vectorize
    // the chroma loop without trying to widen interleaved uint16_t to double.
    alignas(32) float r[kBatchSize], g[kBatchSize], b[kBatchSize];

    for (int i = 0; i < batch; ++i, pixel += 3) {
      r[i] = pixel[0];
      g[i] = pixel[1];
      b[i] = pixel[2];
    }

    for (int i = 0; i < batch; ++i) {
      indices_out[offset + i] = project_rgb48(r[i], g[i], b[i]);
    }

    offset += batch;
  }
}

}  // namespace projection
}  // namespace hdr_vectorscope