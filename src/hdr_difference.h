#pragma once

#include "difference_view.h"
#include "hdr_color.h"
#include <cstdint>
#include <string>

extern "C" {
#include <libavutil/pixfmt.h>
}
struct AVFrame;

namespace hdr_difference {

// In fixed-gain mode, a 100-nit difference maps to diagnostic white.
constexpr float kWhiteDeltaNits = 100.0F;

struct Settings {
  difference_view::Mode mode{difference_view::Mode::LegacyAbs};
  bool luminance_only{false};
  float white_delta_nits{kWhiteDeltaNits};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  AVColorPrimaries left_primaries{AVCOL_PRI_UNSPECIFIED};
  AVColorPrimaries right_primaries{AVCOL_PRI_UNSPECIFIED};
};

// Estimate P99 over a bounded sample of the whole frame, independent of split position.
float estimate_white_delta_nits(const AVFrame& left, const AVFrame& right, AVColorTransferCharacteristic left_trc,
                                AVColorTransferCharacteristic right_trc, bool luminance_only, float sdr_white_nits = hdr_color::kDefaultSdrWhiteNits);

Settings settings_for_frames(const AVFrame& left, const AVFrame& right, difference_view::Mode mode, bool luma_only, float sdr_white_nits);

// Convert full-range RGB48 pairs into a diagnostic RGBA16F scRGB row.
// Output channels visualize BT.2020 component differences, not a reconstructed
// color. Luminance mode visualizes the BT.2020 Y difference in grayscale.
void write_row(const uint16_t* left, const uint16_t* right, uint16_t* output, int pixels,
               AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc, const Settings& settings);

}  // namespace hdr_difference
