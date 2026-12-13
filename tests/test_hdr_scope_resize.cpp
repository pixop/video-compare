#define SDL_MAIN_HANDLED
#include "scope_window.h"
#include "hdr_histogram_presentation.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <utility>

namespace {
void check(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

std::array<int, 2> check_trace_and_labels(SDL_Renderer* renderer) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> pixels{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(pixels != nullptr, "read scope renderer");
  Uint8 r = 0, g = 0, b = 0;
  const bool ok = SDL_ReadSurfacePixel(pixels.get(), pixels->w / 4, pixels->h / 2, &r, &g, &b, nullptr);
  std::array<int, 2> coverage{};
  for (size_t side = 0; side < coverage.size(); ++side) {
    const int pane_x = static_cast<int>(side) * pixels->w / 2;
    int label_pixels = 0;
    for (int y = 4; y < pixels->h - 4; ++y) {
      for (int x = pane_x + 6; x < pane_x + 64; ++x) {
        Uint8 gray = 0;
        Uint8 green = 0;
        Uint8 blue = 0;
        if (SDL_ReadSurfacePixel(pixels.get(), x, y, &gray, &green, &blue, nullptr) && gray > 200 && gray == green && gray == blue) {
          ++label_pixels;
        }
      }
    }
    check(label_pixels > 120, "HDR axis labels missing or too small after resize");
    coverage[side] = label_pixels;
  }
  check(ok && r == 153 && g == 153 && b == 153, "resize/expose lost the waveform texture");
  return coverage;
}

void test_resize() {
  ScopeWindow scope{ScopeWindow::Type::Waveform, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 240});
  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  check(renderer != nullptr, "get scope renderer");
  hdr_scope_job::NativeHdrWaveformResult bitmap;
  bitmap.ok = true;
  bitmap.width = 320;
  bitmap.height = 240;
  bitmap.rgb.assign(320 * 240 * 3, 153);
  scope.apply_native_hdr_waveform_result(std::move(bitmap));
  scope.render();
  const auto original_coverage = check_trace_and_labels(renderer);

  for (const auto type : {SDL_EVENT_WINDOW_RESIZED, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, SDL_EVENT_WINDOW_EXPOSED, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED}) {
    SDL_Event event{};
    event.type = type;
    event.window.windowID = scope.window_id();
    if (type == SDL_EVENT_WINDOW_RESIZED || type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
      event.window.data1 = type == SDL_EVENT_WINDOW_RESIZED ? 412 : 528;
      event.window.data2 = type == SDL_EVENT_WINDOW_RESIZED ? 240 : 320;
      check(SDL_SetWindowSize(window, event.window.data1, event.window.data2), "resize scope window");
      SDL_PumpEvents();
    }
    check(scope.handle_event(event), "scope should consume resize/expose");
    check(scope.native_hdr_should_present(), "scope should request repaint");
    check(!scope.consume_refresh_request(), "resize must not invalidate the HDR waveform job");
    scope.render();
    const auto label_coverage = check_trace_and_labels(renderer);
    if (type == SDL_EVENT_WINDOW_RESIZED) {
      check(label_coverage == original_coverage, "changing window width stretched the HDR labels");
    }
    check(!scope.native_hdr_should_present(), "scope should stop repainting when clean");
  }

  scope.clear_native_hdr_preview();
  check(scope.native_hdr_should_present(), "clearing a waveform must request repaint");
  scope.render();
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> cleared{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(cleared != nullptr, "read cleared scope renderer");
  Uint8 r = 0, g = 0, b = 0;
  check(SDL_ReadSurfacePixel(cleared.get(), cleared->w / 4, cleared->h / 2, &r, &g, &b, nullptr), "read cleared waveform pixel");
  check(r == 0 && g == 0 && b == 0, "clearing the preview must not display the old waveform");

  hdr_scope_job::NativeHdrWaveformResult next;
  next.ok = true;
  next.width = 320;
  next.height = 240;
  next.rgb.assign(320 * 240 * 3, 153);
  scope.apply_native_hdr_waveform_result(std::move(next));
  scope.render();
  check_trace_and_labels(renderer);
}
int max_histogram_bar_blue(SDL_Surface* surface) {
  int max_blue = 0;
  const int x0 = surface->w / 8;
  const int x1 = surface->w / 2 - surface->w / 16;
  const int y0 = surface->h / 3;
  const int y1 = surface->h - 8;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      Uint8 r = 0, g = 0, b = 0;
      if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr)) {
        continue;
      }
      if (b > g && b > r) {
        max_blue = std::max(max_blue, static_cast<int>(b));
      }
    }
  }
  return max_blue;
}

void test_histogram_percent_tick_labels() {
  struct Case {
    float ceiling;
    std::array<const char*, 4> labels;
  };
  const Case cases[] = {
      {1.0F, {"1%", "0.5%", "0.25%", "0%"}},
      {2.0F, {"2%", "1%", "0.5%", "0%"}},
      {5.0F, {"5%", "2.5%", "1.25%", "0%"}},
      {10.0F, {"10%", "5%", "2.5%", "0%"}},
      {20.0F, {"20%", "10%", "5%", "0%"}},
      {25.0F, {"25%", "12.5%", "6.25%", "0%"}},
      {50.0F, {"50%", "25%", "12.5%", "0%"}},
      {100.0F, {"100%", "50%", "25%", "0%"}},
  };
  for (const auto& c : cases) {
    const std::array<float, 4> ticks{{c.ceiling, c.ceiling / 2.0F, c.ceiling / 4.0F, 0.0F}};
    for (size_t i = 0; i < ticks.size(); ++i) {
      check(format_hdr_histogram_percent_tick(ticks[i]) == c.labels[i], "percentage tick labels must represent actual graticule values");
    }
  }
}

struct VectorscopePixelCounts {
  int density_trace{0};
  int green_marker{0};
};

bool is_reference_marker_pixel(const Uint8 r, const Uint8 g, const Uint8 b) {
  const int ri = r;
  const int gi = g;
  const int bi = b;
  const auto near = [](const int a, const int b, const int tol) { return std::abs(a - b) <= tol; };
  constexpr int kTol = 24;
  return (near(ri, 255, kTol) && near(gi, 72, kTol) && near(bi, 72, kTol)) || (near(ri, 72, kTol) && near(gi, 255, kTol) && near(bi, 96, kTol)) || (near(ri, 72, kTol) && near(gi, 140, kTol) && near(bi, 255, kTol)) || (near(ri, 72, kTol) && near(gi, 240, kTol) && near(bi, 255, kTol)) || (near(ri, 255, kTol) && near(gi, 72, kTol) && near(bi, 255, kTol)) || (near(ri, 255, kTol) && near(gi, 232, kTol) && near(bi, 72, kTol));
}

VectorscopePixelCounts count_vectorscope_pixels(SDL_Surface* surface, const int pane_index) {
  VectorscopePixelCounts counts;
  const int pane_x0 = pane_index * surface->w / 2;
  const int pane_x1 = pane_x0 + surface->w / 2;
  const int y0 = surface->h / 8;
  const int y1 = surface->h - surface->h / 8;
  for (int y = y0; y < y1; ++y) {
    for (int x = pane_x0 + 8; x < pane_x1 - 8; ++x) {
      Uint8 r = 0, g = 0, b = 0;
      if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr)) {
        continue;
      }
      if (is_reference_marker_pixel(r, g, b)) {
        ++counts.green_marker;
      }
      const bool density_pixel = (r > 140 && g > 140 && b >= r) || (r > 80 && r == g && b > r);
      const bool graticule_pixel = r == 120 && g == 120 && b == 120;
      if (density_pixel && !graticule_pixel) {
        ++counts.density_trace;
      }
    }
  }
  return counts;
}

int max_vectorscope_brightness(SDL_Surface* surface, const int pane_index) {
  int max_v = 0;
  const int pane_x0 = pane_index * surface->w / 2;
  const int pane_x1 = pane_x0 + surface->w / 2;
  for (int y = surface->h / 6; y < surface->h - surface->h / 6; ++y) {
    for (int x = pane_x0 + 8; x < pane_x1 - 8; ++x) {
      Uint8 r = 0, g = 0, b = 0;
      if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr)) {
        continue;
      }
      if (is_reference_marker_pixel(r, g, b)) {
        continue;
      }
      max_v = std::max(max_v, std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)}));
    }
  }
  return max_v;
}

int count_unavailable_tint(SDL_Surface* surface, const int pane_index) {
  int count = 0;
  const int pane_x0 = pane_index * surface->w / 2;
  const int pane_x1 = pane_x0 + surface->w / 2;
  const int y0 = surface->h / 4;
  const int y1 = surface->h - surface->h / 4;
  for (int y = y0; y < y1; ++y) {
    for (int x = pane_x0; x < pane_x1; ++x) {
      Uint8 r = 0, g = 0, b = 0;
      if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr)) {
        continue;
      }
      if (r > 150 && g > 80 && g < 200 && b > 60 && b < 160) {
        ++count;
      }
    }
  }
  return count;
}

void render_mixed_vectorscope_and_check(SDL_Renderer* renderer, ScopeWindow& scope, const bool hdr_on_left) {
  hdr_scope_job::NativeHdrVectorscopeResult result;
  result.ok = true;
  result.vectorscope_data_valid = true;
  auto fill_hdr = [](hdr_vectorscope::PaneVectorscope& pane) {
    pane.availability = hdr_vectorscope::PaneAvailability::Supported;
    pane.ensure_bins();
    pane.valid_total = 0;
    for (int cr = 0; cr < hdr_vectorscope::kAxisBins; cr += 8) {
      for (int cb = 0; cb < hdr_vectorscope::kAxisBins; cb += 8) {
        const size_t idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(cb, cr));
        pane.bins[idx] = 2000;
        pane.valid_total += 2000;
      }
    }
  };
  auto mark_sdr = [](hdr_vectorscope::PaneVectorscope& pane) {
    pane.availability = hdr_vectorscope::PaneAvailability::Unsupported;
    pane.unavailable_reason = "SDR primaries (needs BT.2020 PQ/HLG)";
  };
  if (hdr_on_left) {
    result.left_trc = AVCOL_TRC_SMPTE2084;
    result.right_trc = AVCOL_TRC_BT709;
    fill_hdr(result.vectorscope_data.left);
    mark_sdr(result.vectorscope_data.right);
  } else {
    result.left_trc = AVCOL_TRC_BT709;
    result.right_trc = AVCOL_TRC_SMPTE2084;
    mark_sdr(result.vectorscope_data.left);
    fill_hdr(result.vectorscope_data.right);
  }
  scope.apply_native_hdr_vectorscope_result(std::move(result));
  scope.render();
  scope.render();
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(surface != nullptr, "read mixed vectorscope");
  const int hdr_pane = hdr_on_left ? 0 : 1;
  const int sdr_pane = hdr_on_left ? 1 : 0;
  check(max_vectorscope_brightness(surface.get(), hdr_pane) > 120, "HDR trace must remain visible beside SDR unavailable pane");
  check(count_unavailable_tint(surface.get(), sdr_pane) > 20, "SDR pane must show unavailable explanation");
  check(count_unavailable_tint(surface.get(), hdr_pane) < count_unavailable_tint(surface.get(), sdr_pane) / 4, "unavailable text must not spill into HDR pane");
}

void test_vectorscope_unavailable_text_stays_in_pane() {
  ScopeWindow scope{ScopeWindow::Type::Vectorscope, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 240});
  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  render_mixed_vectorscope_and_check(renderer, scope, true);
  SDL_Event event{};
  event.type = SDL_EVENT_WINDOW_RESIZED;
  event.window.windowID = scope.window_id();
  event.window.data1 = 480;
  event.window.data2 = 240;
  check(SDL_SetWindowSize(window, event.window.data1, event.window.data2), "resize mixed vectorscope");
  check(scope.handle_event(event), "resize event");
  render_mixed_vectorscope_and_check(renderer, scope, false);
}

void test_vectorscope_resize_keeps_counts() {
  ScopeWindow scope{ScopeWindow::Type::Vectorscope, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 240});
  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  check(renderer != nullptr, "get vectorscope renderer");
  hdr_scope_job::NativeHdrVectorscopeResult result;
  result.ok = true;
  result.vectorscope_data_valid = true;
  result.left_trc = AVCOL_TRC_SMPTE2084;
  result.right_trc = AVCOL_TRC_ARIB_STD_B67;
  const auto fill_density_grid = [](hdr_vectorscope::PaneVectorscope& pane) {
    pane.availability = hdr_vectorscope::PaneAvailability::Supported;
    pane.ensure_bins();
    pane.valid_total = 0;
    for (int cr = 0; cr < hdr_vectorscope::kAxisBins; cr += 8) {
      for (int cb = 0; cb < hdr_vectorscope::kAxisBins; cb += 8) {
        const size_t idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(cb, cr));
        pane.bins[idx] = 4000;
        pane.valid_total += 4000;
      }
    }
  };
  fill_density_grid(result.vectorscope_data.left);
  fill_density_grid(result.vectorscope_data.right);
  scope.apply_native_hdr_vectorscope_result(std::move(result));
  scope.render();
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> before{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(before != nullptr, "read vectorscope renderer");
  const auto before_counts = count_vectorscope_pixels(before.get(), 0);
  check(max_vectorscope_brightness(before.get(), 0) > 120, "vectorscope density must render brightly excluding green markers");
  check(before_counts.density_trace > before_counts.green_marker, "density trace must outweigh green BT.2111 markers");

  SDL_Event event{};
  event.type = SDL_EVENT_WINDOW_RESIZED;
  event.window.windowID = scope.window_id();
  event.window.data1 = 480;
  event.window.data2 = 240;
  check(SDL_SetWindowSize(window, event.window.data1, event.window.data2), "resize vectorscope window");
  check(scope.handle_event(event), "vectorscope resize consumed");
  scope.render();
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> after{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(after != nullptr, "read resized vectorscope");
  const auto after_counts = count_vectorscope_pixels(after.get(), 0);
  check(max_vectorscope_brightness(after.get(), 0) > 120, "resize must keep bright density without rescanning");
  check(after_counts.density_trace > 0, "resize must keep density trace visible");
  check(after_counts.green_marker > 0, "colored BT.2111 markers must remain visible after resize");
  const auto after_hlg = count_vectorscope_pixels(after.get(), 1);
  check(after_hlg.green_marker > 0, "HLG pane markers must remain visible after resize");
}

void test_histogram_resize_keeps_counts() {
  ScopeWindow scope{ScopeWindow::Type::Histogram, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 240});
  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  check(renderer != nullptr, "get histogram renderer");
  hdr_scope_job::NativeHdrHistogramResult result;
  result.ok = true;
  result.histogram_data_valid = true;
  result.left_trc = AVCOL_TRC_SMPTE2084;
  result.right_trc = AVCOL_TRC_SMPTE2084;
  result.percent_axis_ceiling = 25.0F;
  result.histogram_data.left.valid_total = 100;
  result.histogram_data.left.bins[32] = 25;
  result.histogram_data.right.valid_total = 100;
  result.histogram_data.right.bins[48] = 10;
  scope.apply_native_hdr_histogram_result(std::move(result));
  scope.render();
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> before{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(before != nullptr, "read histogram renderer");
  check(max_histogram_bar_blue(before.get()) > 120, "histogram bars must be visible");

  SDL_Event event{};
  event.type = SDL_EVENT_WINDOW_RESIZED;
  event.window.windowID = scope.window_id();
  event.window.data1 = 480;
  event.window.data2 = 240;
  check(SDL_SetWindowSize(window, event.window.data1, event.window.data2), "resize histogram window");
  check(scope.handle_event(event), "histogram resize consumed");
  scope.render();
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> after{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(after != nullptr, "read resized histogram");
  check(max_histogram_bar_blue(after.get()) > 120, "resize must redraw histogram bars without rescanning");
}

}  // namespace

int main() {
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
  SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "SDL init: %s\n", SDL_GetError());
    return EXIT_FAILURE;
  }
  if (!TTF_Init()) {
    std::fprintf(stderr, "TTF init: %s\n", SDL_GetError());
    SDL_Quit();
    return EXIT_FAILURE;
  }
  int result = EXIT_SUCCESS;
  try {
    test_resize();
    test_histogram_percent_tick_labels();
    test_histogram_resize_keeps_counts();
    test_vectorscope_unavailable_text_stays_in_pane();
    test_vectorscope_resize_keeps_counts();
    std::puts("test_hdr_scope_resize: OK");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    result = EXIT_FAILURE;
  }
  TTF_Quit();
  SDL_Quit();
  return result;
}
