#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>
#include "hdr_preview.h"
#include "row_workers.h"

extern "C" {
#include <libavutil/frame.h>
}

namespace {

void check(bool ok, const char* description) {
  if (!ok) {
    throw std::runtime_error(description);
  }
}

constexpr int width = 541, height = 5, stride = width * 3 + 9;
constexpr SDL_Rect roi{3, 1, 533, 3};
constexpr int split = 263, pitch = roi.w + 7;

struct Picture {
  AVFrame frame{};
  std::vector<uint16_t> data;

  explicit Picture(unsigned seed) : data(stride * height) {
    std::mt19937 random(seed);

    for (auto& sample : data) {
      sample = static_cast<uint16_t>(random());
    }

    frame.format = AV_PIX_FMT_RGB48LE;
    frame.width = width;
    frame.height = height;
    frame.linesize[0] = stride * 2;
    frame.data[0] = reinterpret_cast<uint8_t*>(data.data());
    frame.color_trc = AVCOL_TRC_SMPTE2084;
    frame.color_primaries = AVCOL_PRI_BT2020;
  }

  uint16_t* at(int x, int y) { return data.data() + y * stride + x * 3; }
};

int encode(double v, int peak) {
  const double signal = v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055;

  return static_cast<int>(std::lround(peak * signal));
}

// Scalar reference: apply exposure first, then fit each channel into
// the display gamut by finding the shortest distance to a boundary.
std::array<double, 3> reference(const uint16_t* p, const AVFrame& frame, const hdr_preview::Settings& settings, hdr_color::ReferenceLevels levels) {
  const auto photo = hdr_color::hdr_rgb48_pixel_photometry(p[0], p[1], p[2], frame.color_trc, levels, frame.color_primaries);
  const double ev = std::exp2(static_cast<double>(settings.exposure_ev));

  const double y = ev * photo.y_bt2020_nits;
  const double gray = y / (100 + y);
  const auto rgb = hdr_color::mat3_mul(hdr_color::kBt2020ToBt709Matrix, {photo.r_nits, photo.g_nits, photo.b_nits});

  std::array<double, 3> output{};
  double saturation = 1;

  for (int i = 0; i < 3; ++i) {
    output[i] = ev * rgb[i] / (100 + y);

    if (output[i] < 0) {
      saturation = std::min(saturation, gray / (gray - output[i]));
    } else if (output[i] > 1) {
      saturation = std::min(saturation, (1 - gray) / (output[i] - gray));
    }
  }

  for (auto& channel : output) {
    channel = gray + (channel - gray) * saturation;
  }

  return output;
}

void check_video(RowWorkers& workers, hdr_color::HlgReference hlg) {
  Picture left(42), right(123);
  const uint16_t probes[][3] = {{0, 0, 0}, {65535, 65535, 65535}, {65535, 0, 0}, {0, 65535, 0}, {0, 0, 65535}, {1, 2, 3}, {32768, 32768, 32768}};
  int x = roi.x;

  for (const auto& p : probes) {
    std::copy_n(p, 3, left.at(x, roi.y));
    std::copy_n(p, 3, right.at(x + split, roi.y));
    ++x;
  }

  const auto original_left = left.data, original_right = right.data;
  std::vector<uint32_t> pixels(pitch * roi.h, 123);
  hdr_preview::Settings settings;
  settings.levels.right = {203, hlg};

  const std::pair<AVColorTransferCharacteristic, AVColorPrimaries> tags[] = {
      {AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020},
      {AVCOL_TRC_BT709, AVCOL_PRI_BT709},
      {AVCOL_TRC_SMPTE170M, AVCOL_PRI_SMPTE170M},
      {AVCOL_TRC_GAMMA28, AVCOL_PRI_BT470BG},
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709},
      {AVCOL_TRC_BT2020_10, AVCOL_PRI_BT2020},
      {AVCOL_TRC_BT2020_12, AVCOL_PRI_BT2020},
      {AVCOL_TRC_BT709, AVCOL_PRI_BT2020},
      {AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709},
      {AVCOL_TRC_LINEAR, AVCOL_PRI_SMPTE432},
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_SMPTE432},
  };

  for (const auto& tag : tags) {
    right.frame.color_trc = tag.first;
    right.frame.color_primaries = tag.second;

    for (auto format : {SDL_PIXELFORMAT_ARGB2101010, SDL_PIXELFORMAT_ABGR2101010, SDL_PIXELFORMAT_ARGB8888, SDL_PIXELFORMAT_ABGR8888}) {
      settings.format = format;

      const auto* fmt = SDL_GetPixelFormatDetails(format);
      const int peak = (1 << fmt->Rbits) - 1;

      for (float ev : {-16.0F, -2.0F, 0.0F, 0.5F, 3.0F, 16.0F}) {
        settings.exposure_ev = ev;
        hdr_preview::convert(left.frame, right.frame, roi, split, pixels.data(), pitch * 4, settings, workers);

        for (int row = 0; row < roi.h; ++row) {
          for (int i = 0; i < pitch; ++i) {
            const auto v = pixels[row * pitch + i];

            if (i >= roi.w) {
              check(v == 123, "destination row padding overwritten");
              continue;
            }

            auto& src = i < split ? left : right;
            const auto ref = reference(src.at(roi.x + i, roi.y + row), src.frame, settings, i < split ? settings.levels.left : settings.levels.right);
            const int actual[] = {int((v & fmt->Rmask) >> fmt->Rshift), int((v & fmt->Gmask) >> fmt->Gshift), int((v & fmt->Bmask) >> fmt->Bshift)};

            check((v & fmt->Amask) == fmt->Amask, "preview alpha");

            for (int c = 0; c < 3; ++c) {
              check(std::abs(actual[c] - encode(ref[c], peak)) <= 1, "preview exceeds one code of the scalar reference");
            }
          }
        }
      }
    }
  }

  check(left.data == original_left && right.data == original_right, "exposure modified input data");
}

void check_difference(RowWorkers& workers) {
  Picture left(1), right(2);
  std::copy_n(left.at(roi.x, roi.y), 3, right.at(roi.x, roi.y));

  std::vector<uint32_t> pixels(roi.w * roi.h);
  std::vector<uint16_t> native(roi.w * 4);

  using Mode = difference_view::Mode;

  // Both frames still contain the ROI, but the adaptive sampling grid covers
  // the full left frame and would read past the right edge.
  right.frame.width = roi.x + roi.w;
  bool rejected = false;

  try {
    hdr_preview::convert(left.frame, right.frame, roi, 0, pixels.data(), roi.w * 4, {SDL_PIXELFORMAT_ARGB2101010, 0, {}, true, Mode::AbsLinear}, workers);
  } catch (const std::invalid_argument&) {
    rejected = true;
  }

  check(rejected, "adaptive subtraction requires the same canvas on both sides");

  right.frame.width = width;

  for (auto mode : {Mode::LegacyAbs, Mode::AbsLinear, Mode::AbsSqrt, Mode::SignedDiverging}) {
    for (bool luma : {false, true}) {
      const auto diff = hdr_difference::settings_for_frames(left.frame, right.frame, mode, luma, {});
      hdr_difference::write_row(left.at(roi.x, roi.y), right.at(roi.x, roi.y), native.data(), roi.w, left.frame.color_trc, right.frame.color_trc, diff);

      for (float ev : {-4.0F, 2.0F}) {
        const hdr_preview::Settings settings{SDL_PIXELFORMAT_ARGB2101010, ev, {}, true, mode, luma};
        hdr_preview::convert(left.frame, right.frame, roi, 0, pixels.data(), roi.w * 4, settings, workers);

        for (int i = 0; i < roi.w; ++i) {
          for (int c = 0; c < 3; ++c) {
            const int actual = (pixels[i] >> (20 - 10 * c)) & 1023;
            check(std::abs(actual - encode(hdr_color::scrgb_half_to_float(native[i * 4 + c]), 1023)) <= 1, "preview changed difference mapping");
          }
        }
      }
    }
  }
}

}  // namespace

int main() {
  try {
    const SDL_PixelFormat ten[] = {SDL_PIXELFORMAT_ARGB8888, SDL_PIXELFORMAT_ABGR2101010, SDL_PIXELFORMAT_UNKNOWN};
    const SDL_PixelFormat eight[] = {SDL_PIXELFORMAT_ABGR8888, SDL_PIXELFORMAT_UNKNOWN};

    check(hdr_preview::texture_format(ten, false) == SDL_PIXELFORMAT_ABGR2101010, "prefer supported 10-bit uploads");
    check(hdr_preview::texture_format(ten, true) == SDL_PIXELFORMAT_ARGB8888, "linear output requires an sRGB sampler");
    check(hdr_preview::texture_format(eight, false) == SDL_PIXELFORMAT_ABGR8888, "8-bit preview fallback");

    RowWorkers workers(3);
    check_video(workers, {});
    check_video(workers, hdr_color::HlgReference(100));
    check_video(workers, hdr_color::HlgReference(600));
    check_difference(workers);

    std::puts("test_hdr_preview: OK");
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
}
