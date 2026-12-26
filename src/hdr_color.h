#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>

extern "C" {
#include <libavutil/pixfmt.h>
}

namespace hdr_color {

// Absolute scRGB content encoding reference (1.0 scRGB = this many nits at neutral).
// Windows DXGI scRGB uses 80 nits per 1.0. macOS value is a nominal EDR reference only (not calibrated).
constexpr float kWindowsScrgbContentWhiteNits = 80.0F;
constexpr float kMacOsNominalEdrWhiteNits = 100.0F;

constexpr float kDefaultSdrWhiteNits = 100.0F;

// Reference-display BT.1886 with ideal black, in linear BT.709.
float sdr_rgb48_sample_to_relative_linear(uint16_t sample);
constexpr bool is_sdr_comparison_transfer(AVColorTransferCharacteristic trc) {
  return trc == AVCOL_TRC_BT709 || trc == AVCOL_TRC_IEC61966_2_1 || trc == AVCOL_TRC_SMPTE170M || trc == AVCOL_TRC_GAMMA28;
}

constexpr bool is_bt601_primaries(const AVColorPrimaries primaries) {
  return primaries == AVCOL_PRI_BT470BG || primaries == AVCOL_PRI_SMPTE170M;
}

constexpr float kPqSignalMaxNits = 10000.0F;

float platform_scrgb_content_white_nits();

// BT.709 <- BT.2020 (column vectors), matching SDL D3D11/Metal pixel shaders (mat2020to709).
constexpr std::array<float, 9> kBt2020ToBt709Matrix = {{
    1.660496F, -0.587656F, -0.072840F,
    -0.124547F, 1.132895F, -0.008348F,
    -0.018154F, -0.100597F, 1.118751F,
}};

float pq_signal_to_linear_nits(float pq_signal);
float linear_nits_to_pq_signal(float nits);
std::array<uint16_t, 3> linear_bt2020_nits_to_pq_rgb48(const std::array<float, 3>& nits);
// BT.2100 HLG: inverse OETF + OOTF at `hlg_reference_peak_nits` (default 1000).
constexpr float kHlgReferencePeakNits = 1000.0F;
constexpr float kHlgSystemGamma = 1.2F;

float hlg_signal_to_relative_linear(float signal);
// Neutral gray only (equal R=G=B HLG signals); uses BT.2100-3 OOTF on Y_scene, not per-channel gamma.
float hlg_signal_to_display_nits(float signal, float hlg_reference_peak_nits = kHlgReferencePeakNits);
float hlg_rgb48_full_range_sample_to_signal(uint16_t sample);

// BT.2100-3 Table 5: inverse OETF per channel, then one OOTF gain peak * Y_scene^(gamma-1) on RGB.
std::array<float, 3> hlg_relative_rgb_to_display_nits(float rs, float gs, float bs, float hlg_reference_peak_nits);
std::array<float, 3> hlg_rgb48_pixel_to_display_linear_nits(uint16_t r, uint16_t g, uint16_t b, float hlg_reference_peak_nits = kHlgReferencePeakNits);
std::array<float, 3> hdr_rgb48_pixel_to_display_linear_nits(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, float hlg_reference_peak_nits = kHlgReferencePeakNits,
                                                               float sdr_white_nits = kDefaultSdrWhiteNits, AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED);

void ensure_hlg_rgb48_lut_initialized();
float hlg_rgb48_full_range_sample_to_relative_linear(uint16_t sample);

// Process-lifetime RGB48 linearization table, initialized before it is returned.
// PQ entries are in nits; HLG entries are relative scene-linear values. Other transfers return nullptr.
const float* hdr_rgb48_linearization_lut(AVColorTransferCharacteristic transfer);

// Map full-range RGB48 codes back to the same transfer after a display-linear gain.
using Rgb48GainLut = std::array<uint16_t, 65536>;
std::unique_ptr<Rgb48GainLut> make_rgb48_gain_lut(AVColorTransferCharacteristic transfer, float gain);

std::array<float, 3> linear_nits_bt2020_neutral_to_scrgb(float nits, float scrgb_content_white_nits);
std::array<float, 3> pq_rgb48_full_range_pixel_to_scrgb_linear(uint16_t r, uint16_t g, uint16_t b, float scrgb_content_white_nits);
std::array<float, 3> hdr_rgb48_full_range_pixel_to_scrgb_linear(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, float scrgb_content_white_nits,
                                                                float hlg_reference_peak_nits = kHlgReferencePeakNits, float sdr_white_nits = kDefaultSdrWhiteNits, AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED);

float pq_rgb48_full_range_sample_to_nits(uint16_t sample);

// BT.2100 / BT.2020 photometric luminance (linear nits, RGB full-range decoded).
constexpr float kBt2020LumaCoeffR = 0.2627F;
constexpr float kBt2020LumaCoeffG = 0.6780F;
constexpr float kBt2020LumaCoeffB = 0.0593F;

float bt2020_photometric_luminance_nits(float r_nits, float g_nits, float b_nits);

struct HdrRgb48PixelPhotometry {
  bool valid{false};
  float r_nits{0.0F};
  float g_nits{0.0F};
  float b_nits{0.0F};
  float y_bt2020_nits{0.0F};
};

// Same EOTF/inverse OETF+OOTF as playback display upload (full-range RGB48, before FP16/scRGB).
HdrRgb48PixelPhotometry hdr_rgb48_pixel_photometry(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, float hlg_reference_peak_nits = kHlgReferencePeakNits,
                                                float sdr_white_nits = kDefaultSdrWhiteNits, AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED);

const char* native_hdr_transfer_label(AVColorTransferCharacteristic trc);

inline std::array<float, 3> mat3_mul(const std::array<float, 9>& m, const std::array<float, 3>& v) {
  return {
      m[0] * v[0] + m[1] * v[1] + m[2] * v[2],
      m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
      m[6] * v[0] + m[7] * v[1] + m[8] * v[2],
  };
}

// Display-referred SDR decoding. LUT entries are relative to SDR white.
const float* sdr_linearization_lut(AVColorTransferCharacteristic trc);
const std::array<float, 9>& sdr_to_bt2020_matrix(AVColorPrimaries primaries);

// sRGB OETF for normalized display light in [0, 1].
inline float linear_to_srgb(float linear) {
  return linear <= 0.0031308F ? 12.92F * linear : 1.055F * std::pow(linear, 1.0F / 2.4F) - 0.055F;
}

// Upload-only RGB48 to signed linear scRGB RGBA16F. Select once before dispatching rows.
// Returns nullptr for transfers that use the general scalar conversion.
using HdrUploadRow = void (*)(const uint16_t* input, uint16_t* output, int width, float scrgb_white_nits);
HdrUploadRow select_hdr_upload_row(AVColorTransferCharacteristic transfer);

// Per-display cache for channel-independent SDR upload in native HDR mode.
// Prepare on the display thread; workers may read the selected table until
// the next select() call. BT.601 and non-SDR inputs keep their existing paths.
class SdrUploadLut {
 public:
  using Table = std::array<uint16_t, 65536>;

  const Table* select(AVColorTransferCharacteristic transfer, AVColorPrimaries primaries, float scrgb_white_nits, float sdr_white_nits);
  static void convert_row(const uint16_t* input, uint16_t* output, int width, const Table& table);

 private:
  // BT.1886 (shared by BT.709 and SMPTE170M), sRGB, and gamma 2.8.
  std::array<std::unique_ptr<Table>, 3> tables_;
  float scale_ = 0.0F;
};

uint16_t float_to_fp16(float value);
float scrgb_half_to_float(uint16_t half);

// Convert display-referred scRGB framebuffer channels to full-range BT.2020 PQ.
std::array<uint16_t, 3> scrgb_fp16_to_pq_rgb48(uint16_t r, uint16_t g, uint16_t b, float scrgb_content_white_nits);

void ensure_pq_rgb48_lut_initialized();

}  // namespace hdr_color