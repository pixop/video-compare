#include "hdr_preview.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

extern "C" {
#include <libavutil/frame.h>
}

namespace hdr_preview {

SDL_PixelFormat texture_format(const SDL_PixelFormat* supported, bool linear_renderer) {
  // SDL 3.4 Metal and D3D11 rely on the texture sampler to decode sRGB
  // on a linear renderer. Only the 8-bit formats have sRGB samplers.
  if (supported && !linear_renderer) {
    for (const auto* f = supported; *f != SDL_PIXELFORMAT_UNKNOWN; ++f) {
      if (*f == SDL_PIXELFORMAT_ARGB2101010 || *f == SDL_PIXELFORMAT_ABGR2101010) {
        return *f;
      }
    }
  }
  if (supported) {
    for (const auto* f = supported; *f != SDL_PIXELFORMAT_UNKNOWN; ++f) {
      if (*f == SDL_PIXELFORMAT_ARGB8888 || *f == SDL_PIXELFORMAT_ABGR8888) {
        return *f;
      }
    }
  }
  return SDL_PIXELFORMAT_ARGB8888;
}

namespace {

// Prepare both tables before dispatching rows. The difference mapping already
// produces normalized display light, so encode it directly without exposure.
struct Encoder {
  static constexpr int kLast = 32767;
  std::array<uint16_t, kLast + 1> video;
  std::array<uint16_t, 0x3c01> difference;  // Positive binary16 from zero through 1.

  explicit Encoder(unsigned peak) {
    const auto encode = [peak](float v) { return static_cast<uint16_t>(hdr_color::linear_to_srgb(v) * peak + 0.5F); };
    for (size_t i = 0; i < video.size(); ++i) {
      video[i] = encode(static_cast<float>(i) / kLast);
    }
    for (size_t i = 0; i < difference.size(); ++i) {
      difference[i] = encode(hdr_color::scrgb_half_to_float(static_cast<uint16_t>(i)));
    }
  }

  uint32_t operator()(float v) const {
    return video[static_cast<unsigned>(std::min(1.0F, std::max(0.0F, v)) * kLast + 0.5F)];
  }
};

template <unsigned Bits>
const Encoder& encoder() {
  static const Encoder table((1U << Bits) - 1);
  return table;
}

struct Packer {
  const Encoder& encode;
  unsigned r_shift, g_shift, b_shift;
  uint32_t alpha;

  uint32_t pack(uint32_t r, uint32_t g, uint32_t b) const {
    return alpha | (r << r_shift) | (g << g_shift) | (b << b_shift);
  }
};

Packer packer(SDL_PixelFormat format) {
  switch (format) {
    case SDL_PIXELFORMAT_ARGB2101010: return {encoder<10>(), 20, 10, 0, 0xc0000000U};
    case SDL_PIXELFORMAT_ABGR2101010: return {encoder<10>(), 0, 10, 20, 0xc0000000U};
    case SDL_PIXELFORMAT_ARGB8888: return {encoder<8>(), 16, 8, 0, 0xff000000U};
    case SDL_PIXELFORMAT_ABGR8888: return {encoder<8>(), 0, 8, 16, 0xff000000U};
    default: throw std::invalid_argument("Unsupported HDR preview texture format");
  }
}

const uint16_t* pixel(const AVFrame& frame, int x, int y) {
  return reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(y) * frame.linesize[0]) + 3 * x;
}

struct Input {
  const float* lut;
  const std::array<float, 9>* to_bt2020;
  bool hlg;
  float white_nits;

  Input(const AVFrame& frame, float sdr_white)
      : lut(hdr_color::hdr_rgb48_linearization_lut(frame.color_trc)), to_bt2020(nullptr), hlg(frame.color_trc == AVCOL_TRC_ARIB_STD_B67), white_nits(sdr_white) {
    if (!lut) {
      if (!hdr_color::is_sdr_comparison_transfer(frame.color_trc)) {
        throw std::invalid_argument("Unsupported transfer for HDR preview");
      }
      lut = hdr_color::sdr_linearization_lut(frame.color_trc);
      to_bt2020 = &hdr_color::sdr_to_bt2020_matrix(frame.color_primaries);
    }
  }
};

void video_row(const uint16_t* src, uint32_t* dst, int width, const Input& input, float white, const Packer& output) {
  // Contiguous component arrays keep the transfer lookups and packing out
  // of the vectorizable luminance and gamut math.
  constexpr int tile = 128;
  alignas(32) float r[tile], g[tile], b[tile];
  for (int x = 0; x < width; x += tile) {
    const int count = std::min(tile, width - x);
    for (int i = 0; i < count; ++i, src += 3) {
      r[i] = input.lut[src[0]];
      g[i] = input.lut[src[1]];
      b[i] = input.lut[src[2]];
    }
    if (input.to_bt2020) {
      for (int i = 0; i < count; ++i) {
        const auto nits = hdr_color::mat3_mul(*input.to_bt2020, {r[i] * input.white_nits, g[i] * input.white_nits, b[i] * input.white_nits});
        r[i] = nits[0];
        g[i] = nits[1];
        b[i] = nits[2];
      }
    } else if (input.hlg) {
      for (int i = 0; i < count; ++i) {
        const float scene_y = hdr_color::kBt2020LumaCoeffR * r[i] + hdr_color::kBt2020LumaCoeffG * g[i] + hdr_color::kBt2020LumaCoeffB * b[i];
        const float gain = hdr_color::kHlgReferencePeakNits * std::pow(scene_y, hdr_color::kHlgSystemGamma - 1.0F);
        r[i] *= gain;
        g[i] *= gain;
        b[i] *= gain;
      }
    }

    for (int i = 0; i < count; ++i) {
      const float y = hdr_color::kBt2020LumaCoeffR * r[i] + hdr_color::kBt2020LumaCoeffG * g[i] + hdr_color::kBt2020LumaCoeffB * b[i];
      const auto rgb = hdr_color::mat3_mul(hdr_color::kBt2020ToBt709Matrix, {r[i], g[i], b[i]});
      // Reinhard on Y, with the same scale on RGB. If a color would cross
      // black or white, reduce chroma toward that gray just enough to fit.
      const float lo = std::min({rgb[0], rgb[1], rgb[2]});
      const float hi = std::max({rgb[0], rgb[1], rgb[2]});
      // The floor avoids dividing by zero for black, where chroma is zero.
      const float black_bound = y / std::max({y - lo, y, 1e-20F});
      const float white_bound = white / std::max(hi - y, white);
      const float chroma = std::min(black_bound, white_bound);
      const float gain = 1.0F / (y + white);
      r[i] = (y + (rgb[0] - y) * chroma) * gain;
      g[i] = (y + (rgb[1] - y) * chroma) * gain;
      b[i] = (y + (rgb[2] - y) * chroma) * gain;
    }
    for (int i = 0; i < count; ++i) {
      dst[x + i] = output.pack(output.encode(r[i]), output.encode(g[i]), output.encode(b[i]));
    }
  }
}

void difference_row(const uint16_t* left, const uint16_t* right, uint32_t* dst, int width, AVColorTransferCharacteristic left_trc, AVColorTransferCharacteristic right_trc,
                    const hdr_difference::Settings& settings, const Packer& output) {
  // Use exactly the native diagnostic mapping. A small stack tile avoids
  // allocating or converting an entire intermediate FP16 frame.
  constexpr int tile = 256;
  uint16_t mapped[tile * 4];
  const auto& encode = output.encode.difference;
  for (int x = 0; x < width; x += tile) {
    const int count = std::min(tile, width - x);
    hdr_difference::write_row(left + x * 3, right + x * 3, mapped, count, left_trc, right_trc, settings);
    for (int i = 0; i < count; ++i) {
      const auto* p = mapped + 4 * i;
      dst[x + i] = output.pack(encode[p[0]], encode[p[1]], encode[p[2]]);
    }
  }
}

}  // namespace

void convert(const AVFrame& left, const AVFrame& right, const SDL_Rect& roi, int left_width, uint32_t* destination, int pitch_bytes, const Settings& settings, RowWorkers& workers) {
  // Adaptive difference samples both full frames even for a partial upload.
  if (!left.data[0] || !right.data[0] || left.format != AV_PIX_FMT_RGB48LE || right.format != AV_PIX_FMT_RGB48LE || left.width != right.width || left.height != right.height) {
    throw std::invalid_argument("HDR preview requires two RGB48 frames of equal size");
  }
  if (!destination || left_width < 0 || left_width > roi.w || roi.x < 0 || roi.y < 0 || roi.w <= 0 || roi.h <= 0 || roi.x > left.width - roi.w || roi.y > left.height - roi.h ||
      pitch_bytes / 4 < roi.w || pitch_bytes % 4 != 0) {
    throw std::invalid_argument("Invalid HDR preview region or buffer");
  }
  const auto output = packer(settings.format);
  // Fold exposure into the fixed 100-nit midpoint once per upload.
  const float white = 100.0F * std::exp2(-settings.exposure_ev);
  const Input read_left(left, settings.sdr_white_nits), read_right(right, settings.sdr_white_nits);
  const int right_width = roi.w - left_width;
  const bool difference = settings.difference && right_width > 0;
  const auto diff = difference ? hdr_difference::settings_for_frames(left, right, settings.diff_mode, settings.luma_only, settings.sdr_white_nits) : hdr_difference::Settings{};
  workers.run_dynamic(
      roi.h,
      [&](int start, int end) {
        for (int row = start; row < end; ++row) {
          auto* dst = destination + static_cast<ptrdiff_t>(row) * (pitch_bytes / 4);
          const auto* l = pixel(left, roi.x, roi.y + row);
          const auto* r = pixel(right, roi.x + left_width, roi.y + row);
          video_row(l, dst, left_width, read_left, white, output);
          if (difference) {
            difference_row(l + 3 * left_width, r, dst + left_width, right_width, left.color_trc, right.color_trc, diff, output);
          } else {
            video_row(r, dst + left_width, right_width, read_right, white, output);
          }
        }
      },
      suggest_block_rows_by_bytes(roi.w, roi.h, sizeof(uint16_t), 3));
}

}  // namespace hdr_preview
