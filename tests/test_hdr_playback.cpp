#define SDL_MAIN_HANDLED
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>
#include "hdr_native_fp16_upload.h"
#include "hdr_output.h"
#include "hdr_preview.h"
#include "overlay_colors.h"
#include "row_workers.h"

extern "C" {
#include <libavutil/frame.h>
}

namespace {

using Texture = std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)>;

Texture linear_texture(SDL_Renderer* renderer, SDL_TextureAccess access, int width, int height, float white) {
  const auto props = SDL_CreateProperties();
  SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, access);
  SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_RGBA64_FLOAT);
  SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB_LINEAR);
  SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, width);
  SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, height);
  SDL_SetFloatProperty(props, SDL_PROP_TEXTURE_CREATE_SDR_WHITE_POINT_FLOAT, white);

  Texture texture(SDL_CreateTextureWithProperties(renderer, props), SDL_DestroyTexture);

  SDL_DestroyProperties(props);

  return texture;
}

// A float render target exercises SDL's white multiplier without an HDR swapchain.
bool check_readback(SDL_Renderer* renderer) {
  constexpr float white = 2.0F;

  const auto target = linear_texture(renderer, SDL_TEXTUREACCESS_TARGET, 2, 1, white);
  const auto video = linear_texture(renderer, SDL_TEXTUREACCESS_STREAMING, 2, 1, 1.0F);

  // scRGB (1, 2, -0.5) and (0, 0.5, 1), with opaque alpha.
  std::array<uint16_t, 8> pixels{{0x3c00, 0x4000, 0xb800, 0x3c00, 0, 0x3800, 0x3c00, 0x3c00}};

  if (!target || !video || !SDL_SetTextureBlendMode(video.get(), SDL_BLENDMODE_NONE) || !SDL_SetRenderTarget(renderer, target.get())) {
    return false;
  }

  for (auto mode : {SDL_SCALEMODE_NEAREST, SDL_SCALEMODE_LINEAR}) {
    // First replace both pixels, then just the second one. The untouched
    // pixel must survive the filter change and partial write-only lock.
    const SDL_Rect rect = mode == SDL_SCALEMODE_NEAREST ? SDL_Rect{0, 0, 2, 1} : SDL_Rect{1, 0, 1, 1};

    if (rect.x == 1) {
      pixels[4] = 0x4400;  // 4.0, now brighter than the untouched pixel.
    }

    if (!hdr_output::try_write_texture<uint16_t>(video.get(), rect, [&](uint16_t* dst, int) { std::copy_n(pixels.data() + rect.x * 4, rect.w * 4, dst); })) {
      return false;
    }

    if (!SDL_SetTextureScaleMode(video.get(), mode) || !SDL_SetRenderColorScale(renderer, hdr_output::native_video_color_scale(white)) || !SDL_RenderTexture(renderer, video.get(), nullptr, nullptr) ||
        !SDL_SetRenderColorScale(renderer, 1.0F)) {
      return false;
    }

    const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> out(SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);

    if (!out || out->format != SDL_PIXELFORMAT_RGBA64_FLOAT || out->w != 2 || out->h != 1) {
      return false;
    }

    const auto* actual = static_cast<const uint16_t*>(out->pixels);

    for (size_t i = 0; i < pixels.size(); ++i) {
      if (actual[i] != pixels[i]) {
        return SDL_SetError("FP16 channel %zu expected %04x, got %04x", i, pixels[i], actual[i]);
      }
    }
  }

  // A cached white sRGB glyph must exceed SDR white without scaling alpha.
  const Texture glyph(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, 1, 1), SDL_DestroyTexture);
  const Uint8 rgba[] = {255, 255, 255, 255};

  if (!glyph || !SDL_UpdateTexture(glyph.get(), nullptr, rgba, sizeof(rgba))) {
    return false;
  }

  for (const float boost : {1.0F, 1.5F, 2.0F}) {
    const auto colors = overlay::colors(true, boost);
    float scale;

    if (!colors.draw_text(renderer, glyph.get(), nullptr, nullptr) || !SDL_GetRenderColorScale(renderer, &scale) || scale != 1.0F) {
      return SDL_SetError("Overlay failed to restore renderer scale");
    }

    const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> out(SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);

    if (!out || out->format != SDL_PIXELFORMAT_RGBA64_FLOAT) {
      return false;
    }

    const auto* actual = static_cast<const uint16_t*>(out->pixels);
    const uint16_t expected = boost == 1.0F ? 0x4000 : boost == 1.5F ? 0x4200 : 0x4400;  // 2, 3, 4

    if (actual[0] != expected || actual[1] != expected || actual[2] != expected || actual[3] != 0x3c00) {
      return SDL_SetError("Overlay boost %g expected %04x, got %04x", boost, expected, actual[0]);
    }
  }

  return SDL_SetRenderTarget(renderer, nullptr);
}

bool check_reference_levels() {
  // Measure both sides of the actual upload path in scRGB at 75% HLG.
  std::array<uint16_t, 6> input{};
  input.fill(49151);

  AVFrame frame{};
  frame.format = AV_PIX_FMT_RGB48LE;
  frame.width = 2;
  frame.height = 1;
  frame.linesize[0] = sizeof(input);
  frame.data[0] = reinterpret_cast<uint8_t*>(input.data());

  frame.color_trc = AVCOL_TRC_ARIB_STD_B67;
  frame.color_primaries = AVCOL_PRI_BT2020;

  RowWorkers workers(1);
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.row_workers = &workers;
  ctx.levels = {{100, hdr_color::HlgReference(600)}, {203}};

  hdr_color::SdrUploadLut lut;
  ctx.sdr_lut = &lut;

  const auto check_split = [&](float left, float right) {
    std::array<uint16_t, 8> output{};
    hdr_native_fp16_upload::convert_split(frame, frame, 1, output.data(), sizeof(output), ctx, false);

    for (int i : {0, 1, 2, 4, 5, 6}) {
      const float nits = hdr_color::scrgb_half_to_float(output[i]) * ctx.scrgb_content_white_nits;

      if (std::abs(nits - (i < 4 ? left : right)) > 0.15F) {
        std::fprintf(stderr, "FAIL split reference at channel %d, got %g nits\n", i, nits);
        return false;
      }
    }

    // A one-sided texture update must agree with the full split, including tight staging.
    hdr_native_fp16_upload::StagingBuffer staging;

    const auto region = hdr_native_fp16_upload::stage_region(staging, 2, 1, frame, {1, 0, 1, 1}, true, ctx, nullptr, hdr_native_fp16_upload::Pane::Right);

    return std::equal(output.begin() + 4, output.end(), region.upload_pixels);
  };

  if (!check_split(137.946F, 203.147F)) {
    return false;
  }

  // Half-scale gray at 100 and 203 nits of SDR reference white.
  input.fill(32768);
  frame.color_trc = AVCOL_TRC_BT2020_10;

  if (!check_split(18.947F, 38.463F)) {
    return false;
  }

  frame.color_trc = AVCOL_TRC_LINEAR;
  frame.color_primaries = AVCOL_PRI_SMPTE432;

  if (!check_split(50.001F, 101.502F)) {
    return false;
  }

  frame.color_trc = AVCOL_TRC_GAMMA22;
  frame.color_primaries = AVCOL_PRI_BT709;

  if (!check_split(21.764F, 44.182F)) {
    return false;
  }

  input.fill(65535);
  frame.color_trc = AVCOL_TRC_BT709;

  // Both converters retain pointers into the same cache until the rows finish.
  for (float white : {203.0F, 100.0F, 80.0F, 203.0F}) {
    ctx.levels.right.sdr_white_nits = white;

    if (!check_split(100, white)) {
      return false;
    }
  }

  return true;
}

// Time conversion alone, or compare the two SDL submission paths with a
// one-pixel draw and readback to synchronize each sample. No swap or vsync.
bool benchmark(SDL_Renderer* renderer, bool preview = false) {
  constexpr int w = 3840, h = 2160;
  const SDL_Rect full{0, 0, w, h};
  const auto video = renderer ? linear_texture(renderer, SDL_TEXTUREACCESS_STREAMING, w, h, 1.0F) : Texture(nullptr, SDL_DestroyTexture);

  const auto target = renderer ? linear_texture(renderer, SDL_TEXTUREACCESS_TARGET, 1, 1, 1.0F) : Texture(nullptr, SDL_DestroyTexture);

  if (renderer && (!target || !video || !SDL_SetTextureBlendMode(video.get(), SDL_BLENDMODE_NONE) || !SDL_SetRenderTarget(renderer, target.get()))) {
    return false;
  }

  std::vector<uint16_t> left(w * h * 3), right(w * h * 3), staged(preview ? 0 : w * h * 4);
  std::vector<uint32_t> packed(preview ? w * h : 0);

  for (size_t i = 0; i < left.size(); ++i) {
    left[i] = static_cast<uint16_t>((i * 13 + (i % 3) * 211) % 49152);
    right[i] = static_cast<uint16_t>(left[i] + (i % 127));
  }

  AVFrame l{}, r{};
  l.format = r.format = AV_PIX_FMT_RGB48LE;
  l.width = r.width = w;
  l.height = r.height = h;
  l.linesize[0] = r.linesize[0] = w * 6;
  l.color_primaries = r.color_primaries = AVCOL_PRI_BT2020;
  l.data[0] = reinterpret_cast<uint8_t*>(left.data());

  r.data[0] = reinterpret_cast<uint8_t*>(right.data());

  RowWorkers workers;
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.row_workers = &workers;
  ctx.diff_luma_only = true;

  const int paths = renderer ? 2 : 1;

  for (auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67}) {
    l.color_trc = r.color_trc = trc;

    for (bool difference : {false, true}) {
      const auto write = [&](uint16_t* pixels, int pitch) { hdr_native_fp16_upload::convert_split(l, r, w / 2, pixels, pitch, ctx, difference); };

      const hdr_preview::Settings settings{SDL_PIXELFORMAT_ARGB2101010, 0, ctx.levels, difference, ctx.diff_mode, ctx.diff_luma_only};
      std::array<std::array<double, 31>, 2> times{};

      for (int run = 0; run < 34; ++run) {
        for (int step = 0; step < paths; ++step) {
          const int path = (run + step) % paths;  // Alternate which method goes first.
          const auto start = std::chrono::steady_clock::now();

          if (preview) {
            hdr_preview::convert(l, r, full, w / 2, packed.data(), w * 4, settings, workers);
          } else if (path == 1) {
            if (!hdr_output::try_write_texture<uint16_t>(video.get(), full, write)) {
              return false;
            }
          } else {
            write(staged.data(), w * 8);

            if (renderer && !SDL_UpdateTexture(video.get(), &full, staged.data(), w * 8)) {
              return false;
            }
          }

          if (renderer) {
            if (!SDL_RenderTexture(renderer, video.get(), nullptr, nullptr)) {
              return false;
            }

            SDL_Surface* pixel = SDL_RenderReadPixels(renderer, nullptr);
            if (!pixel) {
              return false;
            }

            SDL_DestroySurface(pixel);
          }

          if (run >= 3) {
            times[path][run - 3] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
          }
        }
      }

      for (int path = 0; path < paths; ++path) {
        auto& t = times[path];
        std::sort(t.begin(), t.end());

        const char* method = renderer ? (path ? "lock" : "update") : (preview ? "preview" : "CPU");
        std::printf("BENCH %s 4K split %s %s workers=%d median=%.3f ms p95=%.3f ms\n", method, hdr_color::native_hdr_transfer_label(trc), difference ? "adaptive-luma" : "video", workers.size(), t[15], t[29]);
      }
    }
  }

  return !renderer || SDL_SetRenderTarget(renderer, nullptr);
}

bool test_backend(const char* backend, bool timed) {
  const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(SDL_CreateWindow("HDR scale", 64, 64, SDL_WINDOW_HIDDEN), SDL_DestroyWindow);

  const std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> renderer(window ? SDL_CreateRenderer(window.get(), backend) : nullptr, SDL_DestroyRenderer);
  if (!renderer) {
    return false;
  }

  return check_readback(renderer.get()) && (!timed || benchmark(renderer.get()));
}

}  // namespace

int main() {
  constexpr auto sdr = overlay::colors(false, 3.0F, {255, 165, 0, 128}, {80, 127, 255, 150});
  constexpr auto hdr = overlay::colors(true, 1.5F, sdr.text, sdr.background);

  static_assert(sdr.text_scale == 1.0F && sdr.background.a == 150, "SDR should ignore HDR boost");
  static_assert(hdr.text_scale == 1.5F && hdr.text.g == 165 && hdr.text.a == 128, "Boost should preserve glyph color and opacity");
  static_assert(hdr.background.r == 80 && hdr.background.g == 127 && hdr.background.b == 255 && hdr.background.a == 225, "HDR should preserve background tint");

  for (float white : {1.0F, 2.0F, 2.5F, 0.5F}) {
    if (hdr_output::native_video_color_scale(white) * white != 1.0F) {
      std::fprintf(stderr, "FAIL absolute scRGB white compensation at %g\n", white);
      return EXIT_FAILURE;
    }
  }

  if (hdr_output::native_video_color_scale(0.0F) != 1.0F || !check_reference_levels()) {
    return EXIT_FAILURE;
  }

  const bool timed = std::getenv("HDR_UPLOAD_BENCH") != nullptr;
  const char* backend = std::getenv("HDR_TEST_RENDERER");

  if (backend && *backend) {
    if (!SDL_Init(SDL_INIT_VIDEO) || !test_backend(backend, timed)) {
      std::fprintf(stderr, "FAIL %s scRGB readback: %s\n", backend, SDL_GetError());
      SDL_Quit();
      return EXIT_FAILURE;
    }

    SDL_Quit();
    std::printf("PASS %s linear RGBA16F readback after filter change\n", backend);
  } else if (timed && !benchmark(nullptr)) {
    return EXIT_FAILURE;
  }

  if (std::getenv("HDR_PREVIEW_BENCH") && !benchmark(nullptr, true)) {
    return EXIT_FAILURE;
  }

  std::puts("PASS HDR white compensation");

  return EXIT_SUCCESS;
}
