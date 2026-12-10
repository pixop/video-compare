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

// Rejected prototype (227eb43): key-only identity collides across inputs and omits transfer/primaries.
struct KeyOnlyAdaptiveWhiteDeltaCache {
  std::string left_key;
  std::string right_key;
  bool luminance_only{false};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  float white_delta_nits{kWhiteDeltaNits};

  void invalidate() { left_key.clear(); right_key.clear(); }

  float get_or_estimate(const std::string& left_key_in, const std::string& right_key_in, const AVFrame& left, const AVFrame& right, AVColorTransferCharacteristic left_trc,
                        AVColorTransferCharacteristic right_trc, bool luminance_only_in, float sdr_white_nits_in);
};

// Frame pointer + metadata identity for adaptive white-delta reuse (split-texture upload parity).
struct AdaptiveWhiteDeltaCache {
  const AVFrame* left_frame_{nullptr};
  const AVFrame* right_frame_{nullptr};
  std::string left_key_;
  std::string right_key_;
  AVColorTransferCharacteristic left_trc_{AVCOL_TRC_UNSPECIFIED};
  AVColorTransferCharacteristic right_trc_{AVCOL_TRC_UNSPECIFIED};
  AVColorPrimaries left_primaries_{AVCOL_PRI_UNSPECIFIED};
  AVColorPrimaries right_primaries_{AVCOL_PRI_UNSPECIFIED};
  bool luminance_only_{false};
  float sdr_white_nits_{hdr_color::kDefaultSdrWhiteNits};
  float white_delta_nits_{kWhiteDeltaNits};

  void invalidate();

  float get_or_estimate(const std::string& left_key, const std::string& right_key, const AVFrame& left, const AVFrame& right, AVColorTransferCharacteristic left_trc,
                        AVColorTransferCharacteristic right_trc, bool luminance_only, float sdr_white_nits);
};

// Convert full-range RGB48 pairs into a diagnostic RGBA16F scRGB row.
// Output channels visualize BT.2020 component differences, not a reconstructed
// color. Luminance mode visualizes the BT.2020 Y difference in grayscale.
void write_row(const uint16_t* left, const uint16_t* right, uint16_t* output, int pixels,
               AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc, const Settings& settings);

}  // namespace hdr_difference
