#pragma once

#include <cstdint>

namespace hdr_vectorscope::projection {

int rgb48_native_flat_index(uint16_t r, uint16_t g, uint16_t b);

void rgb48_native_indices_batch(const uint16_t* pixel, int count, int* indices_out);

}  // namespace hdr_vectorscope::projection