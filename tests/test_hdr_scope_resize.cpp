#define SDL_MAIN_HANDLED
#include "hdr_vectorscope.h"
#include "hdr_vectorscope_color.h"
#include "scope_window.h"
#include "hdr_histogram_presentation.h"
#include "hdr_scope_waveform_result.h"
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

bool is_density_trace_pixel(const Uint8 r, const Uint8 g, const Uint8 b) {
  return r > 40 && r == g && b >= r;
}

int trace_luma_at(SDL_Surface* surface, const int x, const int y) {
  if (x < 0 || y < 0 || x >= surface->w || y >= surface->h) {
    return 0;
  }
  Uint8 r = 0, g = 0, b = 0;
  if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr) || !is_density_trace_pixel(r, g, b)) {
    return 0;
  }
  return static_cast<int>(r);
}

struct TraceProbe {
  int left_x{0};
  int left_y{0};
  int right_x{0};
  int right_y{0};
};

TraceProbe trace_probe_for_surface(const int surface_w, const int surface_h) {
  const int pane_w = std::max(1, surface_w / 2);
  const int margin = hdr_luminance_waveform::kDefaultAxisLabelMargin;
  const int usable_w = std::max(1, pane_w - margin - 4);
  const int usable_h = std::max(1, surface_h - hdr_luminance_waveform::kPlotBottomLegend - hdr_luminance_waveform::kPlotTopMargin);
  const int plot_size = std::max(1, std::min(usable_w, usable_h));
  const int plot_x = margin + (usable_w - plot_size) / 2;
  const int plot_y = hdr_luminance_waveform::kPlotTopMargin + (usable_h - plot_size) / 2;
  const auto place = [&](const int cb, const int cr, const int origin_x) {
    const int x = origin_x + plot_x + static_cast<int>(std::lround((static_cast<double>(cb) / 256.0) * static_cast<double>(plot_size - 1)));
    const int y = plot_y + plot_size - 1 - static_cast<int>(std::lround((static_cast<double>(cr) / 256.0) * static_cast<double>(plot_size - 1)));
    return std::pair<int, int>{x, y};
  };
  // Bins away from the BT.2111 marks and from each other. Equal counts, unequal pane peaks.
  const auto left = place(40, 200, 0);
  const auto right = place(210, 30, pane_w);
  return {left.first, left.second, right.first, right.second};
}

hdr_scope_job::NativeHdrVectorscopeResult make_vectorscope_preview() {
  const int left_flat = hdr_vectorscope_color::flat_bin_index(40, 200);
  const int right_flat = hdr_vectorscope_color::flat_bin_index(210, 30);
  const int hot_flat = hdr_vectorscope_color::flat_bin_index(20, 20);
  hdr_scope_job::NativeHdrVectorscopeResult result;
  result.ok = true;
  result.vectorscope_data_valid = true;
  result.vectorscope_data.left.mode = hdr_vectorscope::PaneMode::NativePq;
  result.vectorscope_data.right.mode = hdr_vectorscope::PaneMode::NativePq;
  result.vectorscope_data.left.bins.assign(hdr_vectorscope::kDensityBinCount, 0);
  result.vectorscope_data.right.bins.assign(hdr_vectorscope::kDensityBinCount, 0);
  result.vectorscope_data.left.bins[static_cast<size_t>(left_flat)] = 40;
  result.vectorscope_data.left.bins[static_cast<size_t>(hot_flat)] = 400;
  result.vectorscope_data.right.bins[static_cast<size_t>(right_flat)] = 40;
  result.vectorscope_data.left.valid_total = 440;
  result.vectorscope_data.right.valid_total = 40;
  result.vectorscope_data.shared_peak_count = 400;
  result.vectorscope_data.left.pane_label = "BT.2020 PQ signal";
  result.vectorscope_data.right.pane_label = "BT.2020 PQ signal";
  return result;
}

void test_vectorscope_resize_keeps_trace() {
  ScopeWindow scope{ScopeWindow::Type::Vectorscope, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 240});
  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  check(renderer != nullptr, "get vectorscope renderer");
  scope.apply_native_hdr_vectorscope_result(make_vectorscope_preview());
  scope.render();
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> before{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(before != nullptr, "read vectorscope renderer");
  const TraceProbe before_probe = trace_probe_for_surface(before->w, before->h);
  const int left_luma = trace_luma_at(before.get(), before_probe.left_x, before_probe.left_y);
  const int right_luma = trace_luma_at(before.get(), before_probe.right_x, before_probe.right_y);
  check(left_luma > 40 && right_luma > 40, "density trace must be visible away from reference marks");
  check(left_luma == right_luma, "equal counts must share one brightness scale across panes");

  for (const auto type : {SDL_EVENT_WINDOW_RESIZED, SDL_EVENT_WINDOW_EXPOSED, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED}) {
    SDL_Event event{};
    event.type = type;
    event.window.windowID = scope.window_id();
    if (type == SDL_EVENT_WINDOW_RESIZED) {
      event.window.data1 = 480;
      event.window.data2 = 240;
      check(SDL_SetWindowSize(window, event.window.data1, event.window.data2), "resize vectorscope window");
    }
    check(scope.handle_event(event), "vectorscope resize consumed");
    check(scope.native_hdr_should_present(), "vectorscope must request repaint after geometry change");
    check(!scope.consume_refresh_request(), "resize must not invalidate vectorscope density data");
    scope.render();
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> after{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
    check(after != nullptr, "read resized vectorscope");
    const TraceProbe after_probe = trace_probe_for_surface(after->w, after->h);
    const int after_left = trace_luma_at(after.get(), after_probe.left_x, after_probe.left_y);
    const int after_right = trace_luma_at(after.get(), after_probe.right_x, after_probe.right_y);
    check(after_left > 40 && after_left == after_right, "resize must redraw the density trace on the shared scale");
  }

  scope.clear_native_hdr_preview();
  check(scope.native_hdr_should_present(), "clearing vectorscope must request repaint");
  scope.render();
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> cleared{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(cleared != nullptr, "read cleared vectorscope");
  const TraceProbe cleared_probe = trace_probe_for_surface(cleared->w, cleared->h);
  check(trace_luma_at(cleared.get(), cleared_probe.left_x, cleared_probe.left_y) == 0, "clearing the preview must remove the trace");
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
    test_vectorscope_resize_keeps_trace();
    std::puts("test_hdr_scope_resize: OK");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    result = EXIT_FAILURE;
  }
  TTF_Quit();
  SDL_Quit();
  return result;
}
