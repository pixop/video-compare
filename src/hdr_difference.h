#pragma once

#include <cstdint>

extern "C" {
#include <libavutil/pixfmt.h>
}

namespace hdr_difference {

// One unit of the diagnostic display signal represents a 100-nit difference.
constexpr float kWhiteDeltaNits = 100.0F;

// Convert full-range RGB48 pairs into a diagnostic RGBA16F scRGB row.
// The three output channels visualize BT.2020 component differences, not a
// reconstructed color. In luminance-only mode all three contain the BT.2020 Y difference.
void write_absolute_row(const uint16_t* left, const uint16_t* right, uint16_t* output, int pixels,
                        AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc, bool luminance_only);

}  // namespace hdr_difference
