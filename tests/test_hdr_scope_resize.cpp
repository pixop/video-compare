#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <utility>
#include "hdr_histogram_presentation.h"
#include "hdr_scope_channels.h"
#include "hdr_vectorscope.h"
#include "scope_window.h"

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

void test_buffered_redraw() {
  struct Probe : hdr_scope::Presentation {
    Probe() {
      set_visible(true);
      set_preview(true);
    }

    void clear_preview() override { set_preview(false); }

    void draw(hdr_scope::Canvas& canvas) override {
      auto* target = SDL_GetRenderTarget(canvas.renderer);
      check(target != nullptr, "scope must compose offscreen");
      check(!previous || target == previous, "reuse the buffer at unchanged size");

      previous = target;
      canvas.fill(0, 0, 8, 8, hdr_scope::kGold);
    }

    SDL_Texture* previous{nullptr};
  };

  ScopeWindow scope{ScopeWindow::Type::Waveform, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  auto* renderer = SDL_GetRenderer(SDL_GetWindowFromID(scope.window_id()));
  int w = 0, h = 0;

  check(SDL_GetCurrentRenderOutputSize(renderer, &w, &h), "get scope output size");

  Probe probe;

  for (int i = 0; i < 2; ++i) {
    probe.request_repaint();
    probe.present(renderer, w, h);
    check(probe.previous && !SDL_GetRenderTarget(renderer), "restore the window after composing the scope");
  }
}

void test_resize() {
  ScopeWindow scope{ScopeWindow::Type::Waveform, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 240}, 320, 240);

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
      check(SDL_SyncWindow(window), "wait for scope resize");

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

  scope.set_roi({0, 0, 0, 0}, 320, 240);
  scope.clear_native_hdr_preview();
  check(scope.native_hdr_should_present(), "clearing a waveform must request repaint");

  scope.render();

  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> cleared{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(cleared != nullptr, "read cleared scope renderer");

  Uint8 r = 0, g = 0, b = 0;
  check(SDL_ReadSurfacePixel(cleared.get(), cleared->w / 4, cleared->h / 2, &r, &g, &b, nullptr), "read cleared waveform pixel");
  check(r == 0 && g == 0 && b == 0, "clearing the preview must not display the old waveform");

  scope.set_roi({0, 0, 320, 240}, 320, 240);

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

int check_vectorscope_probes(SDL_Renderer* renderer, bool adjacent_visible) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> pixels{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(pixels != nullptr, "read vectorscope renderer");

  int axis_distance = 0;

  for (int side = 0; side < 2; ++side) {
    // With a shared peak of 1023, 220 * log(1 + count) / log(1024)
    // gives exactly 22 levels per doubling of (1 + count). Avoid half-level
    // ties so optimized compilers agree without relaxing the RGB checks.
    const std::array<Uint8, 4> expected_green{{static_cast<Uint8>(side == 0 ? 255 : 238), 128, 172, 62}};
    std::array<SDL_Point, 4> probes{};
    std::array<int, 4> hits{};

    for (int y = 0; y < pixels->h; ++y) {
      for (int x = side * (pixels->w / 2); x < (side + 1) * (pixels->w / 2); ++x) {
        Uint8 r = 0, g = 0, b = 0;
        check(SDL_ReadSurfacePixel(pixels.get(), x, y, &r, &g, &b, nullptr), "read vectorscope pixel");

        if (r != 0 || g < 40 || b < g) {
          continue;
        }

        const auto match = std::find(expected_green.begin(), expected_green.end(), g);

        if (match == expected_green.end() || b != std::min(255, g + 40)) {
          std::fprintf(stderr, "Vectorscope pane %d at (%d,%d) RGB (%d,%d,%d), expected green in {%d,%d,%d,%d}\n", side, x, y, r, g, b, expected_green[0], expected_green[1], expected_green[2], expected_green[3]);
          throw std::runtime_error("unexpected vectorscope pixel brightness");
        }

        const auto probe = match - expected_green.begin();
        probes[probe] = {x, y};
        ++hits[probe];
      }
    }

    check(hits[0] == 1, "dense neutral probe must survive its sparse collision at full brightness");
    check(hits[1] == 1 && hits[2] == 1, "axis probes must keep their brightness in exactly one pixel");
    check(hits[3] == (adjacent_visible ? 2 : 1), "sparse probes must survive unless they share a pixel with the neutral peak");

    const SDL_Point neutral = probes[0];
    check(probes[1].y == neutral.y && probes[2].x == neutral.x, "vectorscope axis probes must align with neutral");

    const int cb_distance = probes[1].x - neutral.x;
    const int cr_distance = neutral.y - probes[2].y;

    check(cb_distance > 0 && cb_distance == cr_distance, "equal Cb/Cr offsets must cover equal pixel distances");
    check(side == 0 || cb_distance == axis_distance, "vectorscope panes must use the same spatial scale");

    axis_distance = cb_distance;

    // Independent BT.2111-2 main red bar coordinates: left 58% PQ, right 75% HLG.
    // The test probes are 0.25 units from neutral; allow for pixel rounding.
    const double cb = side == 0 ? -0.08094 : -0.10472;
    const double cr = side == 0 ? 0.28983 : 0.375;

    const int red_x = neutral.x + static_cast<int>(std::lround(4 * cb_distance * cb));
    const int red_y = neutral.y - static_cast<int>(std::lround(4 * cr_distance * cr));

    bool red_target = false;

    for (int y = red_y - 6; y <= red_y + 6; ++y) {
      for (int x = red_x - 6; x <= red_x + 6; ++x) {
        Uint8 r = 0, g = 0, b = 0;

        if (SDL_ReadSurfacePixel(pixels.get(), x, y, &r, &g, &b, nullptr) && r == 255 && g == 108 && b == 108) {
          red_target = true;
        }
      }
    }

    check(red_target, "transfer-specific red bar target must remain registered to the trace axes");
  }

  return axis_distance;
}

void test_vectorscope_resize_repaints_retained() {
  ScopeWindow scope{ScopeWindow::Type::Vectorscope, 140, 240, false, 0, true, ScopeColorMode::Yuv, "", true};
  scope.set_roi({0, 0, 280, 240}, 280, 240);

  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  check(renderer != nullptr, "get vectorscope renderer");

  hdr_scope_job::NativeHdrVectorscopeResult result;
  result.ok = true;
  result.vectorscope_data = std::make_unique<hdr_vectorscope::VectorscopeData>();

  auto& left = result.vectorscope_data->left;
  left.status = hdr_vectorscope::PaneStatus::Ok;
  left.plot_transfer = hdr_vectorscope::PanePlotTransfer::NativePq;

  const auto set_bin = [&](const int cb_offset, const int cr_offset, const uint64_t count) {
    const int neutral = hdr_vectorscope::kNeutralBin;
    left.bins[hdr_vectorscope::cb_cr_bins_to_flat_index(neutral + cb_offset, neutral + cr_offset)] = count;
    left.valid_total += count;
  };

  constexpr uint64_t left_peak = 1023;
  constexpr uint64_t right_peak = 511;

  set_bin(0, 0, left_peak);
  set_bin(1, 0, 1);  // Collides with neutral only at the initial width.
  set_bin(64, 0, 15);
  set_bin(0, 64, 63);
  set_bin(-64, -64, 1);

  auto& right = result.vectorscope_data->right;
  right = left;
  right.plot_transfer = hdr_vectorscope::PanePlotTransfer::NativeHlg;

  const auto neutral_index = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::kNeutralBin, hdr_vectorscope::kNeutralBin);
  right.bins[neutral_index] = right_peak;
  right.valid_total -= left_peak - right_peak;

  scope.apply_native_hdr_vectorscope_result(std::move(result));
  scope.render();

  const int before = check_vectorscope_probes(renderer, false);

  SDL_Event event{};
  event.type = SDL_EVENT_WINDOW_RESIZED;
  event.window.windowID = scope.window_id();
  event.window.data1 = 481;
  event.window.data2 = 193;

  check(SDL_SetWindowSize(window, event.window.data1, event.window.data2), "resize vectorscope window");
  check(SDL_SyncWindow(window), "wait for scope resize");

  SDL_PumpEvents();
  check(scope.handle_event(event), "vectorscope resize consumed");
  check(scope.native_hdr_should_present(), "vectorscope resize requests repaint");
  check(!scope.consume_refresh_request(), "vectorscope resize must not invalidate async job");

  scope.render();

  const int after = check_vectorscope_probes(renderer, true);
  check(after > before, "resize must enlarge the square plot when the narrow initial pane widens");
  check(!scope.native_hdr_should_present(), "vectorscope should stop repainting when clean");

  for (const auto type : {SDL_EVENT_WINDOW_EXPOSED, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED}) {
    event.type = type;
    check(scope.handle_event(event) && scope.native_hdr_should_present() && !scope.consume_refresh_request(), "expose/scale change must only request a repaint");

    scope.render();
    check(check_vectorscope_probes(renderer, true) == after, "repaint must retain the plotted counts");
  }
}

using Surface = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;

Surface snapshot(ScopeWindow& scope) {
  scope.render();
  auto* renderer = SDL_GetRenderer(SDL_GetWindowFromID(scope.window_id()));

  Surface pixels{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(pixels != nullptr, "read HDR scope");

  return pixels;
}

template <typename Match>
int count_pixels(const Surface& surface, SDL_Rect area, Match match) {
  int count = 0;

  for (int y = area.y; y < area.y + area.h; ++y) {
    for (int x = area.x; x < area.x + area.w; ++x) {
      Uint8 r = 0, g = 0, b = 0;
      check(SDL_ReadSurfacePixel(surface.get(), x, y, &r, &g, &b, nullptr), "read HDR pixel");

      count += match(r, g, b);
    }
  }

  return count;
}

void test_channel_views(bool swap_layouts) {
  using namespace hdr_scope_job;

  for (auto mode : {ScopeColorMode::Rgb, ScopeColorMode::Yuv}) {
    hdr_scope::Options options;

    if (swap_layouts) {
      options.histogram = hdr_scope::parse_histogram("display_mode=parade", mode);
      options.waveform = hdr_scope::parse_waveform("display=stack", mode);
    }

    ScopeWindow histogram{ScopeWindow::Type::Histogram, 512, 256, false, 0, true, mode, "", true, options};
    ScopeWindow waveform{ScopeWindow::Type::Waveform, 512, 256, false, 0, true, mode, "", true, options};

    histogram.set_roi({0, 0, 320, 240}, 320, 240);
    waveform.set_roi({0, 0, 320, 240}, 320, 240);

    NativeHdrHistogramResult hist;
    NativeHdrWaveformResult wave;

    hist.ok = wave.ok = true;

    const ChannelLayout layout{mode};
    hist.channels = wave.channels = layout;
    hist.histograms.resize(3);

    for (auto& data : hist.histograms) {
      data.left.bins[128] = data.left.valid_total = 10;
      data.right = data.left;
    }

    wave.width = 1020;
    wave.height = swap_layouts ? 255 : 256;
    wave.rgb.resize(wave.width * wave.height * 3);

    for (auto& stats : wave.stats) {
      stats.has_samples = true;
      stats.peak_rows.assign((swap_layouts ? 3 : 1) * wave.width / 2, swap_layouts ? 42 : 128);
    }

    histogram.apply_native_hdr_histogram_result(std::move(hist));
    waveform.apply_native_hdr_waveform_result(std::move(wave));

    for (int w : {1024, 801}) {
      if (w != 1024) {
        for (auto* scope : {&histogram, &waveform}) {
          auto* window = SDL_GetWindowFromID(scope->window_id());
          check(SDL_SetWindowSize(window, w, 256) && SDL_SyncWindow(window), "resize channel plots");
        }

        SDL_PumpEvents();
      }

      const auto bars = snapshot(histogram);
      const auto traces = snapshot(waveform);
      const int pane = bars->w / 2;

      for (int side : {0, 1}) {
        for (int c = 0; c < 3; ++c) {
          const auto color = channel(layout, c);

          const auto matches = [&](int r, int g, int b) { return r == color.r && g == color.g && b == color.b; };

          const SDL_Rect band{side * pane + 90, 42 + c * 69, pane - 90, 42};
          const int x = side * pane + (c * pane) / 3;

          const SDL_Rect column{x, 95, pane / 3, 80};
          check(count_pixels(bars, swap_layouts ? column : band, matches) > 20, "histogram color and order");
          check(count_pixels(traces, swap_layouts ? band : column, matches) > 25, "waveform color and order");
        }
      }
    }
  }
}

void test_overlay_views() {
  using namespace hdr_scope_job;

  for (auto mode : {ScopeColorMode::Rgb, ScopeColorMode::Yuv}) {
    hdr_scope::Options options;
    options.histogram = hdr_scope::parse_histogram("display_mode=overlay:graticule=none", mode);
    options.waveform = hdr_scope::parse_waveform("display=overlay:graticule=none", mode);

    if (mode == ScopeColorMode::Rgb) {
      options.waveform.max_nits = 1000;
    }

    ScopeWindow histogram{ScopeWindow::Type::Histogram, 512, 256, false, 0, true, mode, "", true, options};
    ScopeWindow waveform{ScopeWindow::Type::Waveform, 512, 256, false, 0, true, mode, "", true, options};

    histogram.set_roi({0, 0, 320, 240}, 320, 240);
    waveform.set_roi({0, 0, 320, 240}, 320, 240);

    NativeHdrHistogramResult hist;
    NativeHdrWaveformResult wave;

    hist.ok = wave.ok = true;

    const ChannelLayout layout{mode};
    hist.channels = wave.channels = layout;
    hist.histograms.resize(3);

    for (int c = 0; c < 3; ++c) {
      auto& data = hist.histograms[c];
      data.left.valid_total = data.right.valid_total = 3;
      data.left.bins[128] = 3 - c;
      data.right.bins[128] = c + 1;
      data.left.bins[0] = c;
      data.right.bins[0] = 2 - c;
    }

    constexpr int columns = 2048;
    wave.width = 2 * columns;
    wave.height = 256;
    wave.rgb.resize(wave.width * wave.height * 3);

    for (auto& stats : wave.stats) {
      stats.has_samples = true;
      stats.peak_rows.assign(3 * columns, 128);

      // On the left half, the three peaks coincide only after downscaling.
      for (int i = 0; i < columns / 2; ++i) {
        stats.peak_rows[i] = i % 2 ? 200 : 128;
        stats.peak_rows[columns + i] = i % 2 ? 128 : 200;
      }
    }

    if (mode == ScopeColorMode::Rgb) {
      wave.stats[1].peak_rows[columns / 2] = hdr_luminance_waveform::kPeakAboveRange;
      wave.stats[1].peak_rows[columns + columns / 2] = 0;
      wave.stats[1].peak_nits = 1200;
    }

    histogram.apply_native_hdr_histogram_result(std::move(hist));
    waveform.apply_native_hdr_waveform_result(std::move(wave));

    const auto bars = snapshot(histogram);
    const auto traces = snapshot(waveform);

    for (int side : {0, 1}) {
      const auto present = [&](const Surface& image, SDL_Rect area, unsigned mask) {
        const auto color = overlay_color(layout, mask);

        area.x += side * 512;

        return count_pixels(image, area, [&](int r, int g, int b) { return r == color.r && g == color.g && b == color.b; });
      };

      check(present(bars, {220, 55, 125, 25}, side ? 4 : 1) >= 20, "overlay keeps tallest histogram bar");
      check(present(bars, {220, 120, 125, 25}, side ? 6 : 3) >= 20, "two-channel histogram intersection");
      check(present(bars, {220, 172, 125, 25}, 7) >= 20, "three-channel histogram intersection");
      check(present(traces, {120, 100, 260, 70}, 7) >= 250, "coincident waveform peaks share one color");

      const auto warning = [](int r, int g, int b) { return r == 255 && g == 115 && b == 80; };

      const bool clipped = count_pixels(traces, {side * 512 + 100, 35, 300, 30}, warning) != 0;
      check(clipped == (side == 1 && mode == ScopeColorMode::Rgb), "overlapping traces must not hide a clipped peak");
    }
  }
}

void test_vectorscope_options() {
  using namespace hdr_vectorscope;

  const auto render = [](const char* spec, bool rgb = false) {
    hdr_scope::Options options;
    options.vectorscope = hdr_scope::parse_vectorscope(spec);

    ScopeWindow scope{ScopeWindow::Type::Vectorscope, 400, 432, false, 0, true, ScopeColorMode::Yuv, "", true, options};
    scope.set_roi({0, 0, 800, 432}, 800, 432);

    hdr_scope_job::NativeHdrVectorscopeResult result;
    result.ok = true;
    result.vectorscope_data = std::make_unique<VectorscopeData>();
    result.vectorscope_data->rgb_axes = rgb;

    auto& pane = result.vectorscope_data->left;
    pane.status = PaneStatus::Ok;
    pane.bins[cb_cr_bins_to_flat_index(kNeutralBin + 16, kNeutralBin)] = 100;
    pane.bins[cb_cr_bins_to_flat_index(kNeutralBin - 96, kNeutralBin)] = 100;
    pane.valid_total = 200;

    result.vectorscope_data->right = pane;
    scope.apply_native_hdr_vectorscope_result(std::move(result));

    return snapshot(scope);
  };

  const auto cyan = [](int r, int g, int b) { return !r && g == 255 && b == 255; };
  const auto red = [](int r, int g, int b) { return r == 255 && g == 108 && b == 108; };
  const auto gray = [](int r, int g, int b) { return r > 20 && r == g && g == b; };

  const SDL_Rect plot{0, 28, 400, 404};
  const auto normal = render("zoom=1");
  const auto rgb = render("zoom=1", true);

  check(count_pixels(rgb, {0, 185, 25, 30}, red) > 20, "RGB red/yellow target on the B′=0 axis");
  check(count_pixels(rgb, {235, 182, 25, 24}, gray) > 5, "RGB diagonal for B′=R′");

  const auto white = render("graticule=white");
  const auto no_labels = render("labels=0");
  const auto no_targets = render("targets=0");
  const auto no_grid = render("graticule=none");

  check(count_pixels(normal, plot, red) > 40 && count_pixels(white, plot, red) == 0, "red box must use the chosen target palette");
  check(count_pixels(white, plot, gray) > count_pixels(no_targets, plot, gray), "white graticule must retain target boxes");

  const auto text = [](int r, int g, int b) { return r > 90 && b > g && g > r; };

  check(count_pixels(normal, {205, 40, 35, 25}, text) > 10 && !count_pixels(no_labels, {205, 40, 35, 25}, text), "axis labels must toggle");
  check(count_pixels(no_labels, plot, red) > 40 && !count_pixels(no_targets, plot, red), "target boxes must toggle independently of labels");
  check(!count_pixels(no_grid, plot, gray) && !count_pixels(no_grid, plot, red), "graticule=none hides grid and reference marks");
  check(count_pixels(normal, {220, 226, 9, 9}, cyan) >= 9, "isolated dense signal should be legible");

  const auto zoomed = render("zoom=4:intensity=.5");

  const auto dim = [](int r, int g, int b) { return !r && g == 128 && b == 128; };

  for (int origin : {0, 400}) {
    check(count_pixels(zoomed, {origin + 292, 226, 9, 9}, dim) >= 9, "4x zoom and intensity must align both panes");
    check(!count_pixels(zoomed, {origin, 28, 200, 404}, dim), "off-scale bins must not be clamped to the edge");
    check(count_pixels(zoomed, {origin + 100, 0, 300, 28}, [](int r, int g, int b) { return r > 180 && g < 140 && b < 100; }) > 5, "zoom must report off-scale samples");
  }

  check(!count_pixels(zoomed, plot, red), "off-scale targets must not be clamped to the edge");

  const auto muted = render("intensity=0:graticule=none");

  check(!count_pixels(muted, plot, [](int r, int g, int b) { return r || g || b; }), "intensity zero must suppress all trace pixels");
}

void test_waveform_peak_overlay() {
  hdr_scope::Options options;
  options.waveform = hdr_scope::parse_waveform("max_nits=400:intensity=.5");

  ScopeWindow scope{ScopeWindow::Type::Waveform, 180, 120, false, 0, true, ScopeColorMode::Yuv, "", true, options};
  scope.set_roi({0, 0, 360, 120}, 360, 120);

  hdr_scope_job::NativeHdrWaveformResult result;
  result.ok = true;
  result.transfers = {{AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084}};
  result.width = 1024;
  result.height = 256;

  // Simulate isolated peaks that would be lost to texture downsampling.
  result.rgb.assign(result.width * result.height * 3, 0);

  for (auto& stats : result.stats) {
    stats.has_samples = true;
    stats.peak_nits = 203;
    stats.peak_rows.assign(512, hdr_luminance_waveform::kNoPeak);
    stats.peak_rows.back() = hdr_luminance_waveform::pq_spaced_plot_y(203, 0, result.height, 400);
  }

  result.stats[1].peak_nits = 1000;
  result.stats[1].peak_rows[12] = hdr_luminance_waveform::kPeakAboveRange;

  scope.apply_native_hdr_waveform_result(std::move(result));
  const auto pixels = snapshot(scope);

  const auto gold = [](int r, int g, int b) { return r == 128 && g == 110 && b == 55; };
  const auto warning = [](int r, int g, int b) { return r == 255 && g == 115 && b == 80; };

  for (const int side : {0, 1}) {
    const SDL_Rect plot{side * 180, 28, 180, 92};
    check(count_pixels(pixels, plot, gold) == 1, "downscaled waveform lost the last column peak");
    check(count_pixels(pixels, plot, warning) == side, "over-range marker must remain on the correct side at full brightness");
  }
}

void test_histogram_options() {
  const auto render = [](const char* spec) {
    hdr_scope::Options options;
    options.histogram = hdr_scope::parse_histogram(spec);

    ScopeWindow scope{ScopeWindow::Type::Histogram, 512, 256, false, 0, true, ScopeColorMode::Rgb, "", true, options};
    scope.set_roi({0, 0, 1024, 256}, 1024, 256);

    hdr_scope_job::NativeHdrHistogramResult result;
    result.ok = true;
    result.histograms.resize(1);
    result.left_trc = result.right_trc = AVCOL_TRC_SMPTE2084;

    auto& left = result.histograms.front().left;
    left.valid_total = 10000;
    left.bins[0] = 9999;
    left.bins[128] = 1;

    auto& right = result.histograms.front().right;
    right = left;

    if (options.histogram.max_nits < 10000) {
      right.above_range = 1;
      --right.bins[0];
    }

    scope.apply_native_hdr_histogram_result(std::move(result));

    return snapshot(scope);
  };

  const auto linear = render("levels_mode=linear");
  const auto log = render("levels_mode=logarithmic");
  const auto limited = render("max_nits=1000:graticule=none:levels_mode=logarithmic");

  const auto bar = [](int r, int g, int b) { return r == 140 && g == 184 && b == 235; };

  const SDL_Rect probe{240, 150, 70, 80};
  check(count_pixels(linear, probe, bar) <= 3 && count_pixels(log, probe, bar) > 50, "log mode must reveal the sparse bin");
  check(!count_pixels(log, {0, 229, 1024, 27}, bar), "histogram bars must not touch the nit labels");
  check(count_pixels(limited, {335, 150, 60, 80}, bar) > 50 && !count_pixels(limited, probe, bar), "histogram range must expand on the PQ axis");

  const auto warning = [](int r, int g, int b) { return r == 255 && g == 115 && b == 80; };

  check(count_pixels(limited, {512, 30, 512, 200}, warning) > 100 && !count_pixels(limited, {0, 30, 512, 200}, warning), "only the clipped pane should warn");
}

void test_histogram_resize_keeps_counts() {
  ScopeWindow scope{ScopeWindow::Type::Histogram, 160, 240, false, 0, true, ScopeColorMode::Rgb, "", true};
  scope.set_roi({0, 0, 320, 240}, 320, 240);

  auto* window = SDL_GetWindowFromID(scope.window_id());
  auto* renderer = SDL_GetRenderer(window);
  check(renderer != nullptr, "get histogram renderer");

  hdr_scope_job::NativeHdrHistogramResult result;
  result.ok = true;
  result.histograms.resize(1);
  result.left_trc = AVCOL_TRC_SMPTE2084;
  result.right_trc = AVCOL_TRC_SMPTE2084;
  result.percent_axis_ceiling = 25.0F;

  result.histograms.front().left.valid_total = 100;
  result.histograms.front().left.bins[32] = 25;
  result.histograms.front().right.valid_total = 100;
  result.histograms.front().right.bins[48] = 10;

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
  check(SDL_SyncWindow(window), "wait for scope resize");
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
    test_buffered_redraw();
    test_resize();
    test_histogram_percent_tick_labels();
    test_histogram_resize_keeps_counts();
    test_vectorscope_resize_repaints_retained();
    test_vectorscope_options();

    test_channel_views(false);
    test_channel_views(true);

    test_overlay_views();
    test_histogram_options();
    test_waveform_peak_overlay();
    std::puts("test_hdr_scope_resize: OK");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    result = EXIT_FAILURE;
  }

  TTF_Quit();
  SDL_Quit();

  return result;
}
