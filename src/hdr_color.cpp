#include "hdr_color.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <stdexcept>

namespace hdr_color {

HlgReference::HlgReference(const float peak_nits) : peak_nits_(peak_nits) {
  // BT.2100-3 Table 5, Note 5f gives an extended formula outside the
  // usual production monitoring range of 400 to 2,000 cd/m².
  const double ratio = peak_nits / 1000.0;

  system_gamma_ = static_cast<float>(peak_nits >= 400 && peak_nits <= 2000 ? 1.2 + 0.42 * std::log10(ratio) : 1.2 * std::pow(1.111, std::log2(ratio)));
}

std::array<float, 3> HlgReference::rgb_nits(float r, float g, float b) const {
  const float gain = rgb_gain(r, g, b);
  return {gain * r, gain * g, gain * b};
}

float hlg_signal_to_relative_linear(const float signal) {
  const float e = std::max(0.0F, signal);

  if (e <= 0.5F) {
    return e * e / 3.0F;
  }

  // Rounded OETF constants can otherwise put white just above the selected
  // peak and trigger a false over-range warning in the histogram or waveform.
  if (e == 1.0F) {
    return 1.0F;
  }

  constexpr float a = 0.17883277F;
  constexpr float b = 0.28466892F;
  constexpr float c = 0.55991073F;

  return (std::exp((e - c) / a) + b) / 12.0F;
}

namespace {

constexpr float kPqC1 = 0.8359375F;
constexpr float kPqC2 = 18.8515625F;
constexpr float kPqC3 = 18.6875F;
constexpr float kPqOm1 = 1.0F / 0.1593017578125F;
constexpr float kPqOm2 = 1.0F / 78.84375F;
constexpr float kPqM1 = 0.1593017578125F;
constexpr float kPqM2 = 78.84375F;

std::array<float, 65536> g_pq_rgb48_full_to_nits{};
std::array<float, 65536> g_hlg_rgb48_signal_to_relative{};
std::once_flag g_pq_lut_once;
std::once_flag g_hlg_lut_once;

void build_pq_rgb48_lut() {
  for (uint32_t i = 0; i < 65536U; ++i) {
    const float pq = static_cast<float>(i) / 65535.0F;
    const float ypow = std::pow(pq, kPqOm2);

    const float num = std::max(ypow - kPqC1, 0.0F);
    const float den = kPqC2 - kPqC3 * ypow;

    g_pq_rgb48_full_to_nits[i] = (den > 0.0F) ? (kPqSignalMaxNits * std::pow(num / den, kPqOm1)) : 0.0F;
  }
}

void build_hlg_rgb48_lut() {
  for (uint32_t i = 0; i < 65536U; ++i) {
    const float signal = static_cast<float>(i) / 65535.0F;
    g_hlg_rgb48_signal_to_relative[i] = hlg_signal_to_relative_linear(signal);
  }
}

template <typename Decode>
std::array<float, 65536> make_sdr_lut(Decode decode) {
  std::array<float, 65536> values{};

  for (size_t i = 0; i < values.size(); ++i) {
    values[i] = decode(static_cast<float>(i) / 65535.0F);
  }

  return values;
}

bool uses_scrgb_primaries(AVColorPrimaries primaries) {
  return primaries == AVCOL_PRI_BT709 || primaries == AVCOL_PRI_UNSPECIFIED;
}

}  // namespace

const float* sdr_linearization_lut(const AVColorTransferCharacteristic trc) {
  switch (sdr_curve(trc)) {
    case SdrCurve::Bt1886: {
      static const auto lut = make_sdr_lut([](float v) { return std::pow(v, 2.4F); });
      return lut.data();
    }
    case SdrCurve::Srgb: {
      static const auto lut = make_sdr_lut([](float v) { return v <= 0.04045F ? v / 12.92F : std::pow((v + 0.055F) / 1.055F, 2.4F); });
      return lut.data();
    }
    case SdrCurve::Gamma22: {
      static const auto lut = make_sdr_lut([](float v) { return std::pow(v, 2.2F); });
      return lut.data();
    }
    case SdrCurve::Gamma28: {
      static const auto lut = make_sdr_lut([](float v) { return std::pow(v, 2.8F); });
      return lut.data();
    }
    case SdrCurve::Linear: {
      static const auto lut = make_sdr_lut([](float v) { return v; });
      return lut.data();
    }
    default:
      return nullptr;
  }
}

float sdr_rgb48_sample_to_relative_linear(const uint16_t sample) {
  return sdr_linearization_lut(AVCOL_TRC_BT709)[sample];
}

float platform_scrgb_content_white_nits() {
#if defined(_WIN32)
  return kWindowsScrgbContentWhiteNits;
#elif defined(__APPLE__)
  return kMacOsNominalEdrWhiteNits;
#else
  return kWindowsScrgbContentWhiteNits;
#endif
}

void ensure_pq_rgb48_lut_initialized() {
  std::call_once(g_pq_lut_once, build_pq_rgb48_lut);
}

void ensure_hlg_rgb48_lut_initialized() {
  std::call_once(g_hlg_lut_once, build_hlg_rgb48_lut);
}

const float* hdr_rgb48_linearization_lut(const AVColorTransferCharacteristic transfer) {
  switch (transfer) {
    case AVCOL_TRC_SMPTE2084:
      ensure_pq_rgb48_lut_initialized();
      return g_pq_rgb48_full_to_nits.data();
    case AVCOL_TRC_ARIB_STD_B67:
      ensure_hlg_rgb48_lut_initialized();
      return g_hlg_rgb48_signal_to_relative.data();
    default:
      return nullptr;
  }
}

std::unique_ptr<Rgb48GainLut> make_rgb48_gain_lut(const AVColorTransferCharacteristic transfer, const float gain, const HlgReference hlg) {
  if (gain <= 0.0F) {
    throw std::invalid_argument("HDR input gain must be positive");
  }

  const float* linear = is_sdr_comparison_transfer(transfer) ? sdr_linearization_lut(transfer) : hdr_rgb48_linearization_lut(transfer);
  if (!linear) {
    throw std::invalid_argument("Unsupported transfer for HDR input gain");
  }

  // The HLG OOTF scales scene RGB by Y_scene^(gamma-1). Scaling all three
  // channels by k therefore scales display light by k^gamma, even for colors.
  const double scale = transfer == AVCOL_TRC_ARIB_STD_B67 ? std::pow(static_cast<double>(gain), 1.0 / hlg.system_gamma()) : gain;
  auto table = std::make_unique<Rgb48GainLut>();

  // Both curves are monotone. Walk the playback table once, choosing the
  // closest representable level and clipping at the last code.
  size_t code = 0;

  for (size_t i = 0; i < table->size(); ++i) {
    const double target = scale * linear[i];

    while (code + 1 < table->size() && target > 0.5 * (linear[code] + linear[code + 1])) {
      ++code;
    }

    (*table)[i] = static_cast<uint16_t>(code);
  }

  return table;
}

float hlg_rgb48_full_range_sample_to_relative_linear(const uint16_t sample) {
  ensure_hlg_rgb48_lut_initialized();
  return g_hlg_rgb48_signal_to_relative[sample];
}

float pq_signal_to_linear_nits(float pq_signal) {
  pq_signal = std::max(0.0F, pq_signal);

  const float ypow = std::pow(pq_signal, kPqOm2);
  const float num = std::max(ypow - kPqC1, 0.0F);
  const float den = kPqC2 - kPqC3 * ypow;

  if (den <= 0.0F) {
    return 0.0F;
  }

  return kPqSignalMaxNits * std::pow(num / den, kPqOm1);
}

float linear_nits_to_pq_signal(float nits) {
  nits = std::max(0.0F, nits);

  const float yn = std::min(1.0F, std::max(0.0F, nits / kPqSignalMaxNits));
  const float y = std::pow(yn, kPqM1);

  const float num = kPqC1 + kPqC2 * y;
  const float den = 1.0F + kPqC3 * y;

  return std::pow(num / den, kPqM2);
}

std::array<uint16_t, 3> linear_bt2020_nits_to_pq_rgb48(const std::array<float, 3>& nits) {
  // The final ST 2084 exponent amplifies single-precision cancellation in
  // the ratio enough to reverse adjacent codes on a 16-bit HLG ramp.
  const auto encode = [](const float value) {
    const double y = std::pow(std::min(1.0, std::max(0.0, value / 10000.0)), kPqM1);
    const double ratio = (kPqC1 + kPqC2 * y) / (1.0 + kPqC3 * y);

    return static_cast<uint16_t>(std::lround(65535.0 * std::pow(ratio, kPqM2)));
  };

  return {encode(nits[0]), encode(nits[1]), encode(nits[2])};
}

float pq_rgb48_full_range_sample_to_nits(uint16_t sample) {
  ensure_pq_rgb48_lut_initialized();
  return g_pq_rgb48_full_to_nits[sample];
}

std::array<float, 3> linear_nits_bt2020_neutral_to_scrgb(const float nits, const float scrgb_content_white_nits) {
  const float denom = std::max(scrgb_content_white_nits, 1.0F);
  const float v = nits / denom;

  return mat3_mul(kBt2020ToBt709Matrix, {v, v, v});
}

float hlg_rgb48_full_range_sample_to_signal(const uint16_t sample) {
  return static_cast<float>(sample) / 65535.0F;
}

std::array<float, 3> hlg_rgb48_pixel_to_display_linear_nits(const uint16_t r, const uint16_t g, const uint16_t b, const HlgReference hlg) {
  const float rs = hlg_rgb48_full_range_sample_to_relative_linear(r);
  const float gs = hlg_rgb48_full_range_sample_to_relative_linear(g);
  const float bs = hlg_rgb48_full_range_sample_to_relative_linear(b);

  return hlg.rgb_nits(rs, gs, bs);
}

const std::array<float, 9>& sdr_to_bt2020_matrix(const AVColorPrimaries primaries) {
  // Linear BT.2020 <- BT.709 (same D65 white), for common comparison.
  // clang-format off
  static constexpr std::array<float, 9> to_bt2020{{
      0.627404F, 0.329283F, 0.043313F,
      0.069097F, 0.919540F, 0.011363F,
      0.016392F, 0.088013F, 0.895595F,
  }};
  // clang-format on

  // D65 matrices derived from the H.273 625-line and 525-line primaries.
  // clang-format off
  static constexpr std::array<float, 9> pal_to_2020{{
      0.65503678F, 0.30216096F, 0.04280226F,
      0.07214056F, 0.91663113F, 0.01122832F,
      0.01711337F, 0.09785347F, 0.88503316F,
  }};
  // clang-format on

  // clang-format off
  static constexpr std::array<float, 9> ntsc_to_2020{{
      0.59525421F, 0.34931392F, 0.05543187F,
      0.08124366F, 0.89150330F, 0.02725304F,
      0.01551234F, 0.08191164F, 0.90257602F,
  }};
  // clang-format on

  // P3-D65 (SMPTE EG 432-1) -> XYZ -> BT.2020. Preserve negative
  // components until encoding so saturated P3 red survives scRGB upload.
  // clang-format off
  static constexpr std::array<float, 9> p3_to_2020{{
      0.75383303F, 0.19859737F, 0.04756960F,
      0.04574385F, 0.94177722F, 0.01247893F,
     -0.00121034F, 0.01760172F, 0.98360862F,
  }};

  static constexpr std::array<float, 9> identity{{
      1, 0, 0,
      0, 1, 0,
      0, 0, 1,
  }};
  // clang-format on

  switch (primaries) {
    case AVCOL_PRI_BT470BG:
      return pal_to_2020;
    case AVCOL_PRI_SMPTE170M:
      return ntsc_to_2020;
    case AVCOL_PRI_SMPTE432:
      return p3_to_2020;
    case AVCOL_PRI_BT2020:
      return identity;
    default:
      return to_bt2020;
  }
}

std::array<float, 3> hdr_rgb48_pixel_to_display_linear_nits(const uint16_t r, const uint16_t g, const uint16_t b, const AVColorTransferCharacteristic trc, const ReferenceLevels levels, const AVColorPrimaries primaries) {
  if (trc == AVCOL_TRC_SMPTE2084) {
    return {pq_rgb48_full_range_sample_to_nits(r), pq_rgb48_full_range_sample_to_nits(g), pq_rgb48_full_range_sample_to_nits(b)};
  }
  if (trc == AVCOL_TRC_ARIB_STD_B67) {
    return hlg_rgb48_pixel_to_display_linear_nits(r, g, b, levels.hlg);
  }

  if (is_sdr_comparison_transfer(trc)) {
    const auto& matrix = sdr_to_bt2020_matrix(primaries);
    const auto* lut = sdr_linearization_lut(trc);

    return mat3_mul(matrix, {lut[r] * levels.sdr_white_nits, lut[g] * levels.sdr_white_nits, lut[b] * levels.sdr_white_nits});
  }

  return {0.0F, 0.0F, 0.0F};
}

float hlg_signal_to_display_nits(const float signal, const HlgReference hlg) {
  const float clamped = std::min(1.0F, std::max(0.0F, signal));
  const uint16_t sample = static_cast<uint16_t>(std::lround(clamped * 65535.0F));

  return hlg_rgb48_pixel_to_display_linear_nits(sample, sample, sample, hlg)[0];
}

float bt2020_photometric_luminance_nits(const float r_nits, const float g_nits, const float b_nits) {
  return kBt2020LumaCoeffR * r_nits + kBt2020LumaCoeffG * g_nits + kBt2020LumaCoeffB * b_nits;
}

HdrRgb48PixelPhotometry hdr_rgb48_pixel_photometry(const uint16_t r, const uint16_t g, const uint16_t b, const AVColorTransferCharacteristic trc, const ReferenceLevels levels, const AVColorPrimaries primaries) {
  HdrRgb48PixelPhotometry result;

  if (trc != AVCOL_TRC_SMPTE2084 && trc != AVCOL_TRC_ARIB_STD_B67 && !is_sdr_comparison_transfer(trc)) {
    return result;
  }

  result.valid = true;

  const std::array<float, 3> nits = hdr_rgb48_pixel_to_display_linear_nits(r, g, b, trc, levels, primaries);
  result.r_nits = nits[0];
  result.g_nits = nits[1];
  result.b_nits = nits[2];
  result.y_bt2020_nits = bt2020_photometric_luminance_nits(result.r_nits, result.g_nits, result.b_nits);

  return result;
}

const char* native_hdr_transfer_label(const AVColorTransferCharacteristic trc) {
  if (trc == AVCOL_TRC_SMPTE2084) {
    return "PQ";
  }
  if (trc == AVCOL_TRC_ARIB_STD_B67) {
    return "HLG";
  }
  if (trc == AVCOL_TRC_BT709) {
    return "SDR BT.709";
  }
  if (trc == AVCOL_TRC_IEC61966_2_1) {
    return "sRGB";
  }
  if (trc == AVCOL_TRC_SMPTE170M) {
    return "SDR BT.601";
  }
  if (trc == AVCOL_TRC_BT2020_10 || trc == AVCOL_TRC_BT2020_12) {
    return "SDR BT.2020";
  }
  if (trc == AVCOL_TRC_GAMMA22) {
    return "SDR gamma 2.2";
  }
  if (trc == AVCOL_TRC_GAMMA28) {
    return "SDR gamma 2.8";
  }
  if (trc == AVCOL_TRC_LINEAR) {
    return "SDR linear";
  }

  return "?";
}

std::array<float, 3> hdr_rgb48_full_range_pixel_to_scrgb_linear(
    const uint16_t r,
    const uint16_t g,
    const uint16_t b,
    const AVColorTransferCharacteristic trc,
    const float scrgb_content_white_nits,
    const ReferenceLevels levels,
    const AVColorPrimaries primaries) {
  const float denom = std::max(scrgb_content_white_nits, 1.0F);

  if (is_sdr_comparison_transfer(trc) && uses_scrgb_primaries(primaries)) {
    const float scale = levels.sdr_white_nits / denom;
    const auto* lut = sdr_linearization_lut(trc);

    return {lut[r] * scale, lut[g] * scale, lut[b] * scale};
  }

  const std::array<float, 3> nits = hdr_rgb48_pixel_to_display_linear_nits(r, g, b, trc, levels, primaries);

  return mat3_mul(kBt2020ToBt709Matrix, {nits[0] / denom, nits[1] / denom, nits[2] / denom});
}

std::array<float, 3> pq_rgb48_full_range_pixel_to_scrgb_linear(const uint16_t r, const uint16_t g, const uint16_t b, const float scrgb_content_white_nits) {
  return hdr_rgb48_full_range_pixel_to_scrgb_linear(r, g, b, AVCOL_TRC_SMPTE2084, scrgb_content_white_nits);
}

namespace {

// The upload matrix produces finite signed scRGB with |channel| < 2^16
// even at 10,000 nits and the minimum denominator of 1. Truncate toward
// zero as before, using constant shifts so the packing loop can vectorize.
inline uint16_t pack_finite_fp16(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));

  const uint32_t sign = (bits >> 16) & 0x8000U;
  const uint32_t magnitude = bits & 0x7fffffffU;

  // Drop 13 mantissa bits and rebias the exponent from 127 to 15.
  const uint32_t normal = (magnitude >> 13) - ((127U - 15U) << 10);

  // Half subnormals are integer multiples of 2^-24. Bound the unused
  // result on normal lanes so the float-to-int conversion is always safe.
  const int subnormal = static_cast<int>(std::min(std::abs(value), 1.0F) * 16777216.0F);
  constexpr uint32_t min_normal = (127U - 14U) << 23;

  return static_cast<uint16_t>(sign | (magnitude >= min_normal ? normal : subnormal));
}

}  // namespace

uint16_t float_to_fp16(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));

  const uint32_t magnitude = bits & 0x7fffffffU;

  // Inspect the bits directly so -Ofast cannot remove the NaN check.
  if (magnitude >= ((127U + 16U) << 23)) {
    return magnitude > 0x7f800000U ? 0x7e00U : static_cast<uint16_t>(((bits >> 16) & 0x8000U) | 0x7c00U);
  }

  return pack_finite_fp16(value);
}

namespace {

template <bool Hlg>
void convert_hdr_upload_row(const uint16_t* input, uint16_t* output, const int width, const float scrgb_white_nits, const HlgReference hlg) {
  constexpr int block_width = 16;
  const float denom = std::max(scrgb_white_nits, 1.0F);
  const auto& lut = Hlg ? g_hlg_rgb48_signal_to_relative : g_pq_rgb48_full_to_nits;

  alignas(32) float r[block_width], g[block_width], b[block_width];
  alignas(32) float out_r[block_width], out_g[block_width], out_b[block_width];

  for (int x = 0; x < width; x += block_width) {
    const int count = std::min(block_width, width - x);
    const uint16_t* src = input + 3 * x;

    // Scalar tails can round differently from vectorized pixels under fast math.
    // Pad the last block so even a one-column strip uses the full-row arithmetic.
    uint16_t tail[block_width * 3];

    if (count < block_width) {
      std::fill_n(tail, block_width * 3, 0);
      std::copy_n(src, count * 3, tail);
      src = tail;
    }

    for (int i = 0; i < block_width; ++i, src += 3) {
      const float ri = lut[src[0]], gi = lut[src[1]], bi = lut[src[2]];
      const float gain = Hlg ? hlg.rgb_gain(ri, gi, bi) : 1.0F;

      r[i] = gain * ri / denom;
      g[i] = gain * gi / denom;
      b[i] = gain * bi / denom;
    }

    // Contiguous component arrays let the compiler vectorize across pixels.
    for (int i = 0; i < block_width; ++i) {
      const auto rgb = mat3_mul(kBt2020ToBt709Matrix, {r[i], g[i], b[i]});
      out_r[i] = rgb[0];
      out_g[i] = rgb[1];
      out_b[i] = rgb[2];
    }

    for (int i = 0; i < count; ++i, output += 4) {
      output[0] = pack_finite_fp16(out_r[i]);
      output[1] = pack_finite_fp16(out_g[i]);
      output[2] = pack_finite_fp16(out_b[i]);
      output[3] = 0x3c00U;  // 1.0 in binary16
    }
  }
}

}  // namespace

HdrUploadRow select_hdr_upload_row(const AVColorTransferCharacteristic transfer) {
  if (transfer == AVCOL_TRC_SMPTE2084) {
    ensure_pq_rgb48_lut_initialized();
    return convert_hdr_upload_row<false>;
  }

  if (transfer == AVCOL_TRC_ARIB_STD_B67) {
    ensure_hlg_rgb48_lut_initialized();
    return convert_hdr_upload_row<true>;
  }

  return nullptr;
}

const SdrUploadLut::Table* SdrUploadLut::select(const AVColorTransferCharacteristic transfer, const AVColorPrimaries primaries, const float scrgb_white_nits, const float sdr_white_nits) {
  const auto curve = sdr_curve(transfer);

  if (curve == SdrCurve::Unsupported || !uses_scrgb_primaries(primaries)) {
    return nullptr;
  }

  const float scale = sdr_white_nits / std::max(scrgb_white_nits, 1.0F);
  auto& entries = tables_[static_cast<std::size_t>(curve)];

  // Keep the most recent table alive while selecting the other pane.
  if (entries[0].scale != scale) {
    std::swap(entries[0], entries[1]);
  }

  auto& entry = entries[0];

  if (!entry.table || entry.scale != scale) {
    if (!entry.table) {
      entry.table = std::make_unique<Table>();
    }

    entry.scale = scale;

    const auto* lut = sdr_linearization_lut(transfer);

    for (size_t code = 0; code < entry.table->size(); ++code) {
      (*entry.table)[code] = float_to_fp16(lut[code] * scale);
    }
  }

  return entry.table.get();
}

void SdrUploadLut::convert_row(const uint16_t* input, uint16_t* output, const int width, const Table& table) {
  for (int x = 0; x < width; ++x, input += 3, output += 4) {
    output[0] = table[input[0]];
    output[1] = table[input[1]];
    output[2] = table[input[2]];
    output[3] = 0x3c00U;  // 1.0 in binary16
  }
}

float scrgb_half_to_float(const uint16_t half) {
  const uint32_t exponent = (half >> 10U) & 0x1fU;
  const uint32_t fraction = half & 0x3ffU;

  if (exponent == 0x1fU) {
    return 0.0F;  // Treat non-finite framebuffer samples as black in this channel.
  }

  if (exponent == 0U) {
    const float value = static_cast<float>(fraction) / 16777216.0F;

    return (half & 0x8000U) ? -value : value;
  }

  const uint32_t bits = ((half & 0x8000U) << 16U) | ((exponent + 112U) << 23U) | (fraction << 13U);
  float value;
  std::memcpy(&value, &bits, sizeof(value));

  return value;
}

std::array<uint16_t, 3> scrgb_fp16_to_pq_rgb48(const uint16_t r, const uint16_t g, const uint16_t b, const float scrgb_content_white_nits) {
  // Inverse of kBt2020ToBt709Matrix (column vectors).
  // clang-format off
  constexpr std::array<float, 9> kBt709ToBt2020Matrix = {{
      0.627404F, 0.329283F, 0.043313F,
      0.069097F, 0.919541F, 0.011362F,
      0.016391F, 0.088013F, 0.895595F,
  }};
  // clang-format on

  // Transform signed scRGB before clipping: negative channels can represent wide gamut colors.
  const auto rgb2020 = mat3_mul(kBt709ToBt2020Matrix, {scrgb_half_to_float(r), scrgb_half_to_float(g), scrgb_half_to_float(b)});

  return linear_bt2020_nits_to_pq_rgb48({rgb2020[0] * scrgb_content_white_nits, rgb2020[1] * scrgb_content_white_nits, rgb2020[2] * scrgb_content_white_nits});
}

}  // namespace hdr_color
