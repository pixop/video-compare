#pragma once

#include <cstdint>

namespace hdr_vectorscope {
namespace projection {

// Exact nearest bin on the 257 x 257 BT.2100 Cb/Cr grid (Cb varies fastest).
int rgb48_native_flat_index(uint16_t r, uint16_t g, uint16_t b);

// Same projection for count interleaved full-range RGB48 pixels.
void rgb48_native_indices_batch(const uint16_t* pixel, int count, int* indices_out);

}  // namespace projection
}  // namespace hdr_vectorscope