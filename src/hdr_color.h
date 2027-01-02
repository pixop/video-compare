#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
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

// The same display curve can be signalled by several different transfer tags.
// Keep the original tags for export and select the curve independently of gamut.
enum class SdrCurve { Bt1886, Srgb, Gamma22, Gamma28, Linear, Unsupported };

constexpr SdrCurve sdr_curve(AVColorTransferCharacteristic trc) {
  switch (trc) {
    case AVCOL_TRC_BT709:
    case AVCOL_TRC_SMPTE170M:
    case AVCOL_TRC_BT2020_10:
    case AVCOL_TRC_BT2020_12:
      return SdrCurve::Bt1886;
    case AVCOL_TRC_IEC61966_2_1:
      return SdrCurve::Srgb;
    case AVCOL_TRC_GAMMA22:
      return SdrCurve::Gamma22;
    case AVCOL_TRC_GAMMA28:
      return SdrCurve::Gamma28;
    case AVCOL_TRC_LINEAR:
      return SdrCurve::Linear;
    default:
      return SdrCurve::Unsupported;
  }
}

constexpr bool is_sdr_comparison_transfer(AVColorTransferCharacteristic trc) {
  return sdr_curve(trc) != SdrCurve::Unsupported;
}

constexpr bool is_bt601_primaries(const AVColorPrimaries primaries) {
  return primaries == AVCOL_PRI_BT470BG || primaries == AVCOL_PRI_SMPTE170M;
}

constexpr bool is_supported_sdr_color(AVColorTransferCharacteristic trc, AVColorPrimaries primaries) {
  if (!is_sdr_comparison_transfer(trc)) {
    return false;
  }

  const bool sd = trc != AVCOL_TRC_IEC61966_2_1 && is_bt601_primaries(primaries);

  return sd || primaries == AVCOL_PRI_BT709 || primaries == AVCOL_PRI_BT2020 || primaries == AVCOL_PRI_SMPTE432;
}

constexpr float kPqSignalMaxNits = 10000.0F;

float platform_scrgb_content_white_nits();

// BT.709 <- BT.2020 (column vectors), matching SDL D3D11/Metal pixel shaders (mat2020to709).
// clang-format off
constexpr std::array<float, 9> kBt2020ToBt709Matrix = {{
    1.660496F, -0.587656F, -0.072840F,
    -0.124547F, 1.132895F, -0.008348F,
    -0.018154F, -0.100597F, 1.118751F,
}};
// clang-format on

float pq_signal_to_linear_nits(float pq_signal);
float linear_nits_to_pq_signal(float nits);
std::array<uint16_t, 3> linear_bt2020_nits_to_pq_rgb48(const std::array<float, 3>& nits);

// BT.2100 / BT.2020 photometric luminance coefficients.
constexpr float kBt2020LumaCoeffR = 0.2627F;
constexpr float kBt2020LumaCoeffG = 0.6780F;
constexpr float kBt2020LumaCoeffB = 0.0593F;

// BT.2100-3 Table 5. Derive system gamma once, keeping it paired with the peak.
class HlgReference {
 public:
  constexpr HlgReference() = default;
  explicit HlgReference(float peak_nits);

  float peak_nits() const { return peak_nits_; }

  float system_gamma() const { return system_gamma_; }

  float luminance_nits(float scene_y) const { return ootf_gain(scene_y) * scene_y; }

  // After the inverse OETF, apply one luminance-dependent gain to all channels.
  float rgb_gain(float r, float g, float b) const { return ootf_gain(kBt2020LumaCoeffR * r + kBt2020LumaCoeffG * g + kBt2020LumaCoeffB * b); }

  std::array<float, 3> rgb_nits(float r, float g, float b) const;

 private:
  float ootf_gain(float scene_y) const {
    // Only low reference peaks need protection against pow(0, negative).
    // The floor is below every nonzero RGB48 luminance. Black stays black.
    if (system_gamma_ < 1.0F) {
      scene_y = std::max(scene_y, std::numeric_limits<float>::min());
    }

    return peak_nits_ * std::pow(scene_y, system_gamma_ - 1.0F);
  }

  float peak_nits_{1000.0F};
  float system_gamma_{1.2F};
};

// Shared by playback and analysis. PQ already encodes absolute luminance.
struct ReferenceLevels {
  float sdr_white_nits{kDefaultSdrWhiteNits};
  HlgReference hlg{};
};

struct InputSettings {
  float gain{1.0F};
  ReferenceLevels levels{};
};

// Keep the levels in the same order as the two frames being processed.
struct ReferencePair {
  ReferenceLevels left{};
  ReferenceLevels right{};

  bool match_for(AVColorTransferCharacteristic transfer) const {
    if (transfer == AVCOL_TRC_ARIB_STD_B67) {
      return left.hlg.peak_nits() == right.hlg.peak_nits();
    }

    return !is_sdr_comparison_transfer(transfer) || left.sdr_white_nits == right.sdr_white_nits;
  }
};

float hlg_signal_to_relative_linear(float signal);

// Neutral gray only (equal R=G=B HLG signals); uses BT.2100-3 OOTF on Y_scene, not per-channel gamma.
float hlg_signal_to_display_nits(float signal, HlgReference hlg = {});
float hlg_rgb48_full_range_sample_to_signal(uint16_t sample);

std::array<float, 3> hlg_rgb48_pixel_to_display_linear_nits(uint16_t r, uint16_t g, uint16_t b, HlgReference hlg = {});
std::array<float, 3> hdr_rgb48_pixel_to_display_linear_nits(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, ReferenceLevels levels = {}, AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED);

void ensure_hlg_rgb48_lut_initialized();
float hlg_rgb48_full_range_sample_to_relative_linear(uint16_t sample);

// Process-lifetime RGB48 linearization table, initialized before it is returned.
// PQ entries are in nits; HLG entries are relative scene-linear values. Other transfers return nullptr.
const float* hdr_rgb48_linearization_lut(AVColorTransferCharacteristic transfer);

// Map full-range RGB48 codes back to the same transfer after a display-linear gain.
using Rgb48GainLut = std::array<uint16_t, 65536>;
std::unique_ptr<Rgb48GainLut> make_rgb48_gain_lut(AVColorTransferCharacteristic transfer, float gain, HlgReference hlg = {});

std::array<float, 3> linear_nits_bt2020_neutral_to_scrgb(float nits, float scrgb_content_white_nits);
std::array<float, 3> pq_rgb48_full_range_pixel_to_scrgb_linear(uint16_t r, uint16_t g, uint16_t b, float scrgb_content_white_nits);
std::array<float, 3>
hdr_rgb48_full_range_pixel_to_scrgb_linear(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, float scrgb_content_white_nits, ReferenceLevels levels = {}, AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED);

float pq_rgb48_full_range_sample_to_nits(uint16_t sample);

float bt2020_photometric_luminance_nits(float r_nits, float g_nits, float b_nits);

struct HdrRgb48PixelPhotometry {
  bool valid{false};
  float r_nits{0.0F};
  float g_nits{0.0F};
  float b_nits{0.0F};
  float y_bt2020_nits{0.0F};
};

// Same EOTF/inverse OETF+OOTF as playback display upload (full-range RGB48, before FP16/scRGB).
HdrRgb48PixelPhotometry hdr_rgb48_pixel_photometry(uint16_t r, uint16_t g, uint16_t b, AVColorTransferCharacteristic trc, ReferenceLevels levels = {}, AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED);

const char* native_hdr_transfer_label(AVColorTransferCharacteristic trc);

inline std::array<float, 3> mat3_mul(const std::array<float, 9>& m, const std::array<float, 3>& v) {
  return {
      m[0] * v[0] + m[1] * v[1] + m[2] * v[2],
      m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
      m[6] * v[0] + m[7] * v[1] + m[8] * v[2],
  };
}

// Display-referred SDR decoding. Linear RGB48 code 65535 is 1.0 at SDR white.
// Unsupported transfers return nullptr.
const float* sdr_linearization_lut(AVColorTransferCharacteristic trc);
const std::array<float, 9>& sdr_to_bt2020_matrix(AVColorPrimaries primaries);

// sRGB OETF for normalized display light in [0, 1].
inline float linear_to_srgb(float linear) {
  return linear <= 0.0031308F ? 12.92F * linear : 1.055F * std::pow(linear, 1.0F / 2.4F) - 0.055F;
}

// Upload-only RGB48 to signed linear scRGB RGBA16F. Select once before dispatching rows.
// Returns nullptr for transfers that use the general scalar conversion.
using HdrUploadRow = void (*)(const uint16_t* input, uint16_t* output, int width, float scrgb_white_nits, HlgReference hlg);
HdrUploadRow select_hdr_upload_row(AVColorTransferCharacteristic transfer);

// Per-display cache for channel-independent SDR upload in native HDR mode.
// Prepare on the display thread; workers may read the selected table until
// the next select() call. Only BT.709 primaries can skip the gamut transform.
class SdrUploadLut {
 public:
  using Table = std::array<uint16_t, 65536>;

  const Table* select(AVColorTransferCharacteristic transfer, AVColorPrimaries primaries, float scrgb_white_nits, float sdr_white_nits);
  static void convert_row(const uint16_t* input, uint16_t* output, int width, const Table& table);

 private:
  struct Entry {
    float scale{0};
    std::unique_ptr<Table> table;
  };

  // Each curve can have two simultaneous whites in a split upload.
  std::array<std::array<Entry, 2>, static_cast<std::size_t>(SdrCurve::Unsupported)> tables_;
};

uint16_t float_to_fp16(float value);
float scrgb_half_to_float(uint16_t half);

// Convert display-referred scRGB framebuffer channels to full-range BT.2020 PQ.
std::array<uint16_t, 3> scrgb_fp16_to_pq_rgb48(uint16_t r, uint16_t g, uint16_t b, float scrgb_content_white_nits);

void ensure_pq_rgb48_lut_initialized();

}  // namespace hdr_color
