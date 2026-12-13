#define SDL_MAIN_HANDLED
#include "scope_window.h"
#include "hdr_vectorscope_presentation.h"
#include "hdr_histogram_presentation.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "hdr_luminance_waveform.h"
#include "font_selection.h"
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
void check(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void check(bool ok, const std::string& message) {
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

float blended_text_height(SDL_Renderer* renderer, TTF_Font* font, const char* text) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{TTF_RenderText_Blended(font, text, 0, SDL_Color{220, 220, 220, 255}), SDL_DestroySurface};
  (void)renderer;
  return surface ? static_cast<float>(surface->h) : static_cast<float>(TTF_GetFontHeight(font));
}

float vectorscope_window_scale(SDL_Renderer* renderer, const HdrVectorscopePresentation* presentation = nullptr) {
  if (presentation != nullptr) {
    return presentation->label_display_scale(renderer);
  }
  SDL_Window* window = SDL_GetRenderWindow(renderer);
  return window != nullptr ? SDL_GetWindowDisplayScale(window) : 1.0F;
}

int scope_label_font_size_for_scale(const float window_scale) {
  return std::max(16, static_cast<int>(std::lround(16.0F * window_scale)));
}

void measure_vectorscope_chrome(SDL_Renderer* renderer, const int drawable_h, const bool reserve_footer, float& header_h, float& footer_h, const float window_scale) {
  const int font_size = scope_label_font_size_for_scale(window_scale);
  const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR vectorscope labels"), TTF_CloseFont};
  const float pad = std::max(6.0F, font_size * 0.375F);
  const float cr_h = blended_text_height(renderer, font.get(), "Cr ↑");
  const float cb_h = blended_text_height(renderer, font.get(), "Cb →");
  const float side_h = blended_text_height(renderer, font.get(), "L");
  const float key_label_h = blended_text_height(renderer, font.get(), "R");
  const float legend_h = std::max(blended_text_height(renderer, font.get(), "HLG75"), blended_text_height(renderer, font.get(), "PQ58"));
  const float header_row_h = std::max({cr_h, cb_h, side_h, legend_h});
  header_h = pad + header_row_h + pad;
  footer_h = reserve_footer ? pad + key_label_h + pad : 0.0F;
  (void)drawable_h;
}

int header_band_bottom(SDL_Renderer* renderer, SDL_Surface* surface, const float window_scale) {
  float header_h = 0.0F;
  float footer_h = 0.0F;
  measure_vectorscope_chrome(renderer, surface->h, true, header_h, footer_h, window_scale);
  return static_cast<int>(std::ceil(header_h));
}

int footer_band_top(SDL_Renderer* renderer, SDL_Surface* surface, const float window_scale) {
  float header_h = 0.0F;
  float footer_h = 0.0F;
  measure_vectorscope_chrome(renderer, surface->h, true, header_h, footer_h, window_scale);
  return static_cast<int>(std::floor(static_cast<float>(surface->h) - footer_h));
}

void marker_drawable_coords(SDL_Renderer* renderer, const int drawable_w, const int drawable_h, const int pane_index, const int cb, const int cr, int& out_x, int& out_y, const float window_scale) {
  float header_h = 0.0F;
  float footer_h = 0.0F;
  measure_vectorscope_chrome(renderer, drawable_h, true, header_h, footer_h, window_scale);
  const int plot_side = hdr_vectorscope::plot_bitmap_side_for_pane(drawable_w, drawable_h, header_h, footer_h);
  const int texture_w = plot_side * 2;
  const int texture_h = plot_side;
  const float pane_w = static_cast<float>(drawable_w) / 2.0F;
  const float pane_x = static_cast<float>(pane_index) * pane_w;
  const float source_pane_w = static_cast<float>(texture_w) / 2.0F;
  const float plot_source_w = std::max(1.0F, source_pane_w);
  const float plot_dst_w = std::max(1.0F, pane_w);
  const float top_reserved = header_h;
  const float plot_area_h = std::max(1.0F, static_cast<float>(drawable_h) - header_h - footer_h);
  const float plot_uniform_scale = std::min(plot_dst_w / plot_source_w, plot_area_h / static_cast<float>(texture_h));
  const int pane_bitmap_w = texture_w / 2;
  const int pane_bitmap_h = texture_h;
  const hdr_vectorscope::PanePlotGeometry plot_geom = hdr_vectorscope::pane_plot_geometry(pane_bitmap_w, pane_bitmap_h);
  const int px = (cb * std::max(0, plot_geom.plot_w - 1)) / (hdr_vectorscope::kAxisBins - 1);
  const int py = (cr * std::max(0, plot_geom.plot_h - 1)) / (hdr_vectorscope::kAxisBins - 1);
  const float bitmap_x = static_cast<float>(plot_geom.plot_x + px);
  const float bitmap_y = static_cast<float>(plot_geom.plot_y + py);
  const float dst_w = plot_source_w * plot_uniform_scale;
  const float dst_h = static_cast<float>(texture_h) * plot_uniform_scale;
  const float dst_x = pane_x + (plot_dst_w - dst_w) / 2.0F;
  const float dst_y = top_reserved + (plot_area_h - dst_h) / 2.0F;
  out_x = static_cast<int>(std::lround(dst_x + bitmap_x * plot_uniform_scale));
  out_y = static_cast<int>(std::lround(dst_y + bitmap_y * plot_uniform_scale));
}

int max_luma_window(SDL_Surface* surface, const int cx, const int cy, const int radius) {
  int peak = 0;
  for (int y = std::max(0, cy - radius); y <= std::min(surface->h - 1, cy + radius); ++y) {
    for (int x = std::max(0, cx - radius); x <= std::min(surface->w - 1, cx + radius); ++x) {
      Uint8 r = 0;
      Uint8 g = 0;
      Uint8 b = 0;
      if (SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr)) {
        peak = std::max(peak, std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)}));
      }
    }
  }
  return peak;
}

bool is_reference_marker_pixel(const Uint8 r, const Uint8 g, const Uint8 b) {
  const int ri = r;
  const int gi = g;
  const int bi = b;
  const auto near = [](const int a, const int b, const int tol) { return std::abs(a - b) <= tol; };
  constexpr int kTol = 24;
  return (near(ri, 255, kTol) && near(gi, 72, kTol) && near(bi, 72, kTol)) || (near(ri, 72, kTol) && near(gi, 255, kTol) && near(bi, 96, kTol)) || (near(ri, 72, kTol) && near(gi, 140, kTol) && near(bi, 255, kTol)) || (near(ri, 72, kTol) && near(gi, 240, kTol) && near(bi, 255, kTol)) || (near(ri, 255, kTol) && near(gi, 72, kTol) && near(bi, 255, kTol)) || (near(ri, 255, kTol) && near(gi, 232, kTol) && near(bi, 72, kTol));
}

VectorscopePixelCounts count_vectorscope_pixels(SDL_Renderer* renderer, SDL_Surface* surface, const int pane_index) {
  VectorscopePixelCounts counts;
  const int pane_x0 = pane_index * surface->w / 2;
  const int pane_x1 = pane_x0 + surface->w / 2;
  const int y0 = surface->h / 8;
  const int y1 = std::min(surface->h - surface->h / 8, std::max(surface->h / 8 + 1, footer_band_top(renderer, surface, vectorscope_window_scale(renderer)) - 8));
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

int count_signal_legend_pixels(SDL_Surface* surface, int pane_index);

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
  const int sdr_legend_count = count_signal_legend_pixels(surface.get(), sdr_pane);
  const int hdr_legend_count = count_signal_legend_pixels(surface.get(), hdr_pane);
  check(sdr_legend_count < std::max(4, hdr_legend_count / 4), "SDR unavailable pane must not render PQ58/HLG75 legend");
  check(hdr_legend_count >= 8, "HDR pane must retain PQ58/HLG75 legend");
  check(count_vectorscope_pixels(renderer, surface.get(), sdr_pane).green_marker < 4, "SDR unavailable pane must not render reference marker glyphs");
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
  const auto before_counts = count_vectorscope_pixels(renderer, before.get(), 0);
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
  const auto after_counts = count_vectorscope_pixels(renderer, after.get(), 0);
  check(max_vectorscope_brightness(after.get(), 0) > 120, "resize must keep bright density without rescanning");
  check(after_counts.density_trace > 0, "resize must keep density trace visible");
  check(after_counts.green_marker > 0, "colored BT.2111 markers must remain visible after resize");
  const auto after_hlg = count_vectorscope_pixels(renderer, after.get(), 1);
  check(after_hlg.green_marker > 0, "HLG pane markers must remain visible after resize");
}

bool is_ui_text_pixel(const Uint8 r, const Uint8 g, const Uint8 b) {
  if (r > 195 && g > 195 && b > 195 && r == g && g == b) {
    return true;
  }
  if (g > 170 && g > r + 20 && g > b + 20) {
    return true;
  }
  if (r > 200 && g > 190 && b > 160 && g >= b) {
    return true;
  }
  return false;
}

bool is_signal_legend_pixel(const Uint8 r, const Uint8 g, const Uint8 b) {
  if (r > 205 && g > 205 && b > 205 && r == g && g == b) {
    return false;
  }
  return std::abs(static_cast<int>(r) - 200) <= 24 && std::abs(static_cast<int>(g) - 220) <= 24 && std::abs(static_cast<int>(b) - 200) <= 24 && g >= r && g >= b;
}

int count_signal_legend_pixels(SDL_Surface* surface, const int pane_index) {
  int count = 0;
  const int pane_x0 = pane_index * surface->w / 2;
  const int pane_x1 = pane_x0 + surface->w / 2;
  const int y1 = std::max(1, surface->h / 6);
  const int x0 = pane_x0 + 4;
  const int x1 = pane_x1 - 4;
  for (int y = 0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      Uint8 r = 0, g = 0, b = 0;
      if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr)) {
        continue;
      }
      if (is_signal_legend_pixel(r, g, b)) {
        ++count;
      }
    }
  }
  return count;
}

struct PixelBox {
  int min_x{0};
  int min_y{0};
  int max_x{-1};
  int max_y{-1};
  int count{0};

  bool valid() const { return count > 0; }

  bool overlaps(const PixelBox& other) const {
    return valid() && other.valid() && min_x <= other.max_x && max_x >= other.min_x && min_y <= other.max_y && max_y >= other.min_y;
  }
};

void grow_box(PixelBox& box, const int x, const int y) {
  if (!box.valid()) {
    box.min_x = box.max_x = x;
    box.min_y = box.max_y = y;
  } else {
    box.min_x = std::min(box.min_x, x);
    box.max_x = std::max(box.max_x, x);
    box.min_y = std::min(box.min_y, y);
    box.max_y = std::max(box.max_y, y);
  }
  ++box.count;
}

std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> open_scope_label_font(SDL_Renderer* renderer, const float window_scale) {
  const int font_size = scope_label_font_size_for_scale(window_scale);
  return {open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR vectorscope labels"), TTF_CloseFont};
}

std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> render_label_surface(TTF_Font* font, const char* text, const SDL_Color color) {
  return {TTF_RenderText_Blended(font, text, 0, color), SDL_DestroySurface};
}

int label_surface_width(TTF_Font* font, const char* text, const SDL_Color color) {
  const auto surface = render_label_surface(font, text, color);
  return surface ? surface->w : 0;
}

struct TextureDeleter {
  void operator()(SDL_Texture* texture) const { SDL_DestroyTexture(texture); }
};
using ScopedTexture = std::unique_ptr<SDL_Texture, TextureDeleter>;

std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> render_composited_label_reference(SDL_Renderer* renderer, TTF_Font* font, const char* text, const SDL_Color color) {
  const auto blended = render_label_surface(font, text, color);
  check(blended != nullptr, "render label for composited glyph reference");
  const int w = blended->w;
  const int h = blended->h;
  ScopedTexture target{SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, w, h)};
  check(target != nullptr, "create glyph reference render target");
  SDL_Texture* prior_target = SDL_GetRenderTarget(renderer);
  check(SDL_SetRenderTarget(renderer, target.get()), "set glyph reference render target");
  SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
  check(SDL_RenderClear(renderer), "clear glyph reference render target");
  ScopedTexture label{SDL_CreateTextureFromSurface(renderer, blended.get())};
  check(label != nullptr, "create glyph reference texture");
  const SDL_FRect dst{0.0F, 0.0F, static_cast<float>(w), static_cast<float>(h)};
  check(SDL_RenderTexture(renderer, label.get(), nullptr, &dst), "draw glyph reference texture");
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> composited{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
  check(composited != nullptr, "read glyph reference render target before present");
  check(SDL_SetRenderTarget(renderer, prior_target), "restore glyph reference render target");
  check(composited->w == w && composited->h == h, "glyph reference surface size");
  return composited;
}

bool output_matches_composited_ink(const Uint8 r, const Uint8 g, const Uint8 b, const Uint8 ref_r, const Uint8 ref_g, const Uint8 ref_b) {
  const int ref_luma = std::max({static_cast<int>(ref_r), static_cast<int>(ref_g), static_cast<int>(ref_b)});
  const int out_luma = std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
  if (ref_luma < 8) {
    return out_luma < 12;
  }
  if (out_luma < 6) {
    return false;
  }
  constexpr int kTol = 5;
  return std::abs(static_cast<int>(r) - static_cast<int>(ref_r)) <= kTol && std::abs(static_cast<int>(g) - static_cast<int>(ref_g)) <= kTol &&
         std::abs(static_cast<int>(b) - static_cast<int>(ref_b)) <= kTol;
}

struct ReferenceGlyphProbe {
  int ref_ink{0};
  int matched{0};
  int dest_x{0};
  int dest_y{0};
  PixelBox footprint;
};

ReferenceGlyphProbe probe_reference_glyph(SDL_Surface* output, SDL_Surface* reference, const int dest_x, const int dest_y, const int slot_x0, const int slot_y0, const int slot_x1, const int slot_y1) {
  ReferenceGlyphProbe probe;
  if (!output || !reference) {
    return probe;
  }
  for (int y = 0; y < reference->h; ++y) {
    for (int x = 0; x < reference->w; ++x) {
      Uint8 ref_r = 0;
      Uint8 ref_g = 0;
      Uint8 ref_b = 0;
      Uint8 ref_a = 0;
      if (!SDL_ReadSurfacePixel(reference, x, y, &ref_r, &ref_g, &ref_b, &ref_a)) {
        continue;
      }
      const int ref_luma = std::max({static_cast<int>(ref_r), static_cast<int>(ref_g), static_cast<int>(ref_b)});
      if (ref_luma < 8) {
        continue;
      }
      const int out_x = dest_x + x;
      const int out_y = dest_y + y;
      if (out_x < slot_x0 || out_x > slot_x1 || out_y < slot_y0 || out_y > slot_y1) {
        continue;
      }
      ++probe.ref_ink;
      Uint8 out_r = 0;
      Uint8 out_g = 0;
      Uint8 out_b = 0;
      if (!SDL_ReadSurfacePixel(output, out_x, out_y, &out_r, &out_g, &out_b, nullptr)) {
        continue;
      }
      if (output_matches_composited_ink(out_r, out_g, out_b, ref_r, ref_g, ref_b)) {
        ++probe.matched;
        grow_box(probe.footprint, out_x, out_y);
      }
    }
  }
  return probe;
}

ReferenceGlyphProbe probe_reference_glyph_best_fit(SDL_Surface* output, SDL_Surface* reference, const int expect_x, const int expect_y, const int slot_x0, const int slot_y0, const int slot_x1, const int slot_y1) {
  ReferenceGlyphProbe best;
  if (!output || !reference) {
    return best;
  }
  const int min_dx = std::max(slot_x0, expect_x - 3);
  const int max_dx = std::max(min_dx, std::min(slot_x1 - reference->w + 1, expect_x + 3));
  const int min_dy = std::max(slot_y0, expect_y - 2);
  const int max_dy = std::max(min_dy, std::min(slot_y1 - reference->h + 1, expect_y + 2));
  for (int dest_y = min_dy; dest_y <= max_dy; ++dest_y) {
    for (int dest_x = min_dx; dest_x <= max_dx; ++dest_x) {
      ReferenceGlyphProbe candidate = probe_reference_glyph(output, reference, dest_x, dest_y, slot_x0, slot_y0, slot_x1, slot_y1);
      if (candidate.matched > best.matched) {
        candidate.dest_x = dest_x;
        candidate.dest_y = dest_y;
        best = candidate;
      }
    }
  }
  return best;
}

struct TextDrawSlot {
  int dest_x{0};
  int dest_y{0};
  int slot_x0{0};
  int slot_y0{0};
  int slot_x1{0};
  int slot_y1{0};
};

bool complete_label_matches(SDL_Surface* output, SDL_Surface* reference, const ReferenceGlyphProbe& placement, const TextDrawSlot& slot) {
  // Include the full reference when checking for clipping, and the full
  // assigned slot when checking for ink in areas that should stay blank.
  const int ref_right = placement.dest_x + reference->w - 1;
  const int ref_bottom = placement.dest_y + reference->h - 1;
  for (int y = std::min(slot.slot_y0, placement.dest_y); y <= std::max(slot.slot_y1, ref_bottom); ++y) {
    for (int x = std::min(slot.slot_x0, placement.dest_x); x <= std::max(slot.slot_x1, ref_right); ++x) {
      Uint8 ref_r = 0;
      Uint8 ref_g = 0;
      Uint8 ref_b = 0;
      if (x >= placement.dest_x && x <= ref_right && y >= placement.dest_y && y <= ref_bottom &&
          !SDL_ReadSurfacePixel(reference, x - placement.dest_x, y - placement.dest_y, &ref_r, &ref_g, &ref_b, nullptr)) {
        return false;
      }
      if (x < slot.slot_x0 || x > slot.slot_x1 || y < slot.slot_y0 || y > slot.slot_y1) {
        if (std::max({ref_r, ref_g, ref_b}) >= 8) {
          return false;
        }
        continue;
      }

      Uint8 out_r = 0;
      Uint8 out_g = 0;
      Uint8 out_b = 0;
      if (!SDL_ReadSurfacePixel(output, x, y, &out_r, &out_g, &out_b, nullptr) ||
          !output_matches_composited_ink(out_r, out_g, out_b, ref_r, ref_g, ref_b)) {
        return false;
      }
    }
  }
  return true;
}

TextDrawSlot legend_draw_slot(SDL_Renderer* renderer, SDL_Surface* surface, const int pane_index, TTF_Font* font, const AVColorTransferCharacteristic trc, const int legend_w, const int legend_h, const float window_scale) {
  TextDrawSlot slot;
  const float drawable_w = static_cast<float>(surface->w);
  const int font_size = scope_label_font_size_for_scale(window_scale);
  const float pad = std::max(6.0F, static_cast<float>(font_size) * 0.375F);
  float header_h = 0.0F;
  float footer_h = 0.0F;
  measure_vectorscope_chrome(renderer, surface->h, true, header_h, footer_h, window_scale);
  const float cr_h = blended_text_height(renderer, font, "Cr ↑");
  const float cb_h = blended_text_height(renderer, font, "Cb →");
  const float side_h = blended_text_height(renderer, font, "L");
  const float max_legend_h = std::max(blended_text_height(renderer, font, "HLG75"), blended_text_height(renderer, font, "PQ58"));
  const float header_row_h = std::max({cr_h, cb_h, side_h, max_legend_h});
  const float pane_w = drawable_w / 2.0F;
  const float pane_x = static_cast<float>(pane_index) * pane_w;
  const int side_w = label_surface_width(font, pane_index == 0 ? "L" : "R", pane_index == 0 ? SDL_Color{255, 160, 160, 255} : SDL_Color{160, 160, 255, 255});
  const float legend_x = pane_x + pane_w - pad - static_cast<float>(side_w) - 4.0F - static_cast<float>(legend_w);
  const float legend_y = pad + (header_row_h - static_cast<float>(legend_h)) / 2.0F;
  slot.dest_x = static_cast<int>(std::round(legend_x));
  slot.dest_y = static_cast<int>(std::round(legend_y));
  slot.slot_x0 = slot.dest_x;
  slot.slot_y0 = std::max(0, static_cast<int>(std::floor(pad)));
  slot.slot_x1 = std::min(surface->w - 1, slot.dest_x + std::max(legend_w, 1) - 1);
  slot.slot_y1 = std::min(surface->h - 1, static_cast<int>(std::floor(header_h)) - 1);
  (void)footer_h;
  (void)trc;
  return slot;
}

TextDrawSlot footer_marker_draw_slot(SDL_Renderer* renderer, SDL_Surface* surface, const int pane_index, TTF_Font* font, const size_t marker_index, const SDL_Color color, const char* label_text, const int label_w, const float window_scale) {
  TextDrawSlot slot;
  const float drawable_w = static_cast<float>(surface->w);
  const int font_size = scope_label_font_size_for_scale(window_scale);
  const float pad = std::max(6.0F, static_cast<float>(font_size) * 0.375F);
  float header_h = 0.0F;
  float footer_h = 0.0F;
  measure_vectorscope_chrome(renderer, surface->h, true, header_h, footer_h, window_scale);
  const float pane_w = drawable_w / 2.0F;
  const float pane_x = static_cast<float>(pane_index) * pane_w;
  const float pane_left = pane_x;
  const float pane_right = pane_x + pane_w;
  const float key_left = pane_left + pad;
  const float key_right = pane_right - pad;
  const float slot_w = (key_right - key_left) / 6.0F;
  const float footer_top = static_cast<float>(surface->h) - footer_h;
  const float key_label_h = blended_text_height(renderer, font, "R");
  const float markers_y = footer_top + pad + (footer_h - pad - key_label_h) / 2.0F;
  const float slot_center = key_left + (static_cast<float>(marker_index) + 0.5F) * slot_w;
  const float dest_x = slot_center - static_cast<float>(label_w) / 2.0F;
  slot.dest_x = static_cast<int>(std::round(dest_x));
  slot.dest_y = static_cast<int>(std::round(markers_y));
  slot.slot_x0 = static_cast<int>(std::floor(key_left + static_cast<float>(marker_index) * slot_w));
  slot.slot_x1 = static_cast<int>(std::ceil(key_left + (static_cast<float>(marker_index) + 1.0F) * slot_w)) - 1;
  slot.slot_y0 = static_cast<int>(std::floor(footer_top));
  slot.slot_y1 = surface->h - 1;
  return slot;
}

std::string glyph_probe_context(SDL_Renderer* renderer, SDL_Surface* surface, const int pane_index, const char* label, const ReferenceGlyphProbe& probe, const TextDrawSlot& slot,
                                const float display_scale) {
  int drawable_w = surface ? surface->w : 0;
  int drawable_h = surface ? surface->h : 0;
  if (renderer != nullptr) {
    SDL_GetRenderOutputSize(renderer, &drawable_w, &drawable_h);
  }
  const char* renderer_name = renderer != nullptr ? SDL_GetRendererName(renderer) : "n/a";
  std::ostringstream out;
  out << " drawable=" << drawable_w << 'x' << drawable_h << " pane=" << pane_index << " label=" << label << " renderer=" << (renderer_name ? renderer_name : "n/a") << " display_scale=" << display_scale << " expected_dest=(" << slot.dest_x << ',' << slot.dest_y << ")"
      << " slot=[" << slot.slot_x0 << ',' << slot.slot_y0 << ".." << slot.slot_x1 << ',' << slot.slot_y1 << "]"
      << " matched=" << probe.matched << "/" << probe.ref_ink << " footprint=";
  if (probe.footprint.valid()) {
    out << '[' << probe.footprint.min_x << ',' << probe.footprint.min_y << ".." << probe.footprint.max_x << ',' << probe.footprint.max_y << ']';
  } else {
    out << "empty";
  }
  return out.str();
}

struct VectorscopePresentationHarness {
  SDL_Window* window{nullptr};
  SDL_Renderer* renderer{nullptr};
  HdrVectorscopePresentation presentation;

  explicit VectorscopePresentationHarness(const int window_w, const int window_h) {
    window = SDL_CreateWindow("hdr vectorscope test", window_w, window_h, SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    check(window != nullptr, "create vectorscope presentation test window");
    const SDL_PropertiesID renderer_properties = SDL_CreateProperties();
    SDL_SetPointerProperty(renderer_properties, SDL_PROP_RENDERER_CREATE_WINDOW_POINTER, window);
    SDL_SetNumberProperty(renderer_properties, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB);
    SDL_SetNumberProperty(renderer_properties, SDL_PROP_RENDERER_CREATE_PRESENT_VSYNC_NUMBER, 0);
    renderer = SDL_CreateRendererWithProperties(renderer_properties);
    SDL_DestroyProperties(renderer_properties);
    check(renderer != nullptr, "create vectorscope presentation test renderer");
    presentation.set_visible(true);
  }

  VectorscopePresentationHarness(const VectorscopePresentationHarness&) = delete;
  VectorscopePresentationHarness& operator=(const VectorscopePresentationHarness&) = delete;

  ~VectorscopePresentationHarness() {
    if (renderer != nullptr) {
      SDL_DestroyRenderer(renderer);
    }
    if (window != nullptr) {
      SDL_DestroyWindow(window);
    }
  }

  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> capture(hdr_scope_job::NativeHdrVectorscopeResult&& result) {
    presentation.apply(std::move(result));
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    check(SDL_RenderClear(renderer), "clear vectorscope presentation test target");
    int drawable_w = 0;
    int drawable_h = 0;
    check(SDL_GetCurrentRenderOutputSize(renderer, &drawable_w, &drawable_h) && drawable_w > 0 && drawable_h > 0, "vectorscope presentation test drawable size");
    (void)presentation.texture_for_present(renderer);
    presentation.draw(renderer, drawable_w, drawable_h);
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface};
    check(surface != nullptr, "read vectorscope presentation test target before present");
    return surface;
  }
};

bool is_hit_test_excluded_pixel(const Uint8 r, const Uint8 g, const Uint8 b) {
  return is_ui_text_pixel(r, g, b) || is_signal_legend_pixel(r, g, b);
}

void check_pane_reference_glyphs(SDL_Renderer* renderer, SDL_Surface* surface, const int pane_index, const AVColorTransferCharacteristic trc, const SDL_Color* marker_colors,
                                 const float window_scale, const bool require_complete_labels = false) {
  const auto font = open_scope_label_font(renderer, window_scale);
  const char* legend_text = trc == AVCOL_TRC_ARIB_STD_B67 ? "HLG75" : "PQ58";
  const SDL_Color legend_color{200, 220, 200, 255};
  const auto legend_ref = render_composited_label_reference(renderer, font.get(), legend_text, legend_color);
  const TextDrawSlot legend_slot = legend_draw_slot(renderer, surface, pane_index, font.get(), trc, legend_ref->w, legend_ref->h, window_scale);
  const ReferenceGlyphProbe legend_probe = probe_reference_glyph_best_fit(surface, legend_ref.get(), legend_slot.dest_x, legend_slot.dest_y, legend_slot.slot_x0, legend_slot.slot_y0, legend_slot.slot_x1,
                                                                             legend_slot.slot_y1);
  const int legend_required = std::max(8, legend_probe.ref_ink / 3);
  check(legend_probe.ref_ink >= 8, "PQ58/HLG75 legend reference must have readable ink");
  if (require_complete_labels ? !complete_label_matches(surface, legend_ref.get(), legend_probe, legend_slot) : legend_probe.matched < legend_required) {
    check(false, std::string("PQ58/HLG75 signal-level legend must match its SDL reference") + glyph_probe_context(renderer, surface, pane_index, legend_text, legend_probe, legend_slot, window_scale));
  }
  check(legend_probe.footprint.max_x - legend_probe.footprint.min_x + 1 >= 14, "signal-level legend must span readable glyph width");
  check(legend_probe.footprint.max_y - legend_probe.footprint.min_y + 1 >= 5, "signal-level legend must span readable glyph height");
  check(legend_probe.footprint.max_y < header_band_bottom(renderer, surface, window_scale), "signal-level legend must stay in header band");
  const auto markers = hdr_vectorscope::reference_markers_for_transfer(trc);
  std::array<PixelBox, 6> boxes{};
  for (size_t i = 0; i < boxes.size(); ++i) {
    const auto marker_ref = render_composited_label_reference(renderer, font.get(), markers[i].label, marker_colors[i]);
    const TextDrawSlot marker_slot = footer_marker_draw_slot(renderer, surface, pane_index, font.get(), i, marker_colors[i], markers[i].label, marker_ref->w, window_scale);
    const ReferenceGlyphProbe marker_probe = probe_reference_glyph_best_fit(surface, marker_ref.get(), marker_slot.dest_x, marker_slot.dest_y, marker_slot.slot_x0, marker_slot.slot_y0, marker_slot.slot_x1,
                                                                             marker_slot.slot_y1);
    const int marker_required = std::max(6, marker_probe.ref_ink / 3);
    boxes[i] = marker_probe.footprint;
    check(marker_probe.ref_ink >= 6, "BT.2111 target ID reference must have readable ink");
    if (require_complete_labels ? !complete_label_matches(surface, marker_ref.get(), marker_probe, marker_slot) : marker_probe.matched < marker_required) {
      check(false, std::string("BT.2111 target ID glyph must match its SDL reference") + glyph_probe_context(renderer, surface, pane_index, markers[i].label, marker_probe, marker_slot, window_scale));
    }
    if (std::abs(marker_probe.dest_x - marker_slot.dest_x) > 3) {
      check(false, std::string("BT.2111 target ID must render in assigned footer slot") + glyph_probe_context(renderer, surface, pane_index, markers[i].label, marker_probe, marker_slot, window_scale));
    }
    check(boxes[i].max_x - boxes[i].min_x + 1 >= 3, "BT.2111 target ID glyph must have readable width");
    check(boxes[i].max_y - boxes[i].min_y + 1 >= 4, "BT.2111 target ID glyph must have readable height");
    check(boxes[i].min_y >= footer_band_top(renderer, surface, window_scale), "BT.2111 target ID must stay in footer band");
  }
  for (size_t i = 0; i < boxes.size(); ++i) {
    for (size_t j = i + 1; j < boxes.size(); ++j) {
      if (boxes[i].overlaps(boxes[j])) {
        const int overlap_w = std::min(boxes[i].max_x, boxes[j].max_x) - std::max(boxes[i].min_x, boxes[j].min_x) + 1;
        const int overlap_h = std::min(boxes[i].max_y, boxes[j].max_y) - std::max(boxes[i].min_y, boxes[j].min_y) + 1;
        check(overlap_w <= 2 && overlap_h <= 2, "BT.2111 target ID glyphs must not overlap in footer band");
      }
    }
  }
}

hdr_scope_job::NativeHdrVectorscopeResult make_vectorscope_hit_miss_result(const bool hit_target, const int pane_index, const int cb, const int cr, const AVColorTransferCharacteristic left_trc, const AVColorTransferCharacteristic right_trc) {
  constexpr uint64_t kSentinelCount = 80000;
  constexpr int kSentinelCb = 12;
  constexpr int kSentinelCr = 12;
  hdr_scope_job::NativeHdrVectorscopeResult result;
  result.ok = true;
  result.vectorscope_data_valid = true;
  result.left_trc = left_trc;
  result.right_trc = right_trc;
  const auto fill_pane = [&](hdr_vectorscope::PaneVectorscope& pane) {
    pane.availability = hdr_vectorscope::PaneAvailability::Supported;
    pane.ensure_bins();
    std::fill(pane.bins.begin(), pane.bins.end(), 0ULL);
    const size_t sentinel_idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(kSentinelCb, kSentinelCr));
    pane.bins[sentinel_idx] = kSentinelCount;
    pane.valid_total = kSentinelCount;
  };
  fill_pane(result.vectorscope_data.left);
  fill_pane(result.vectorscope_data.right);
  hdr_vectorscope::PaneVectorscope& pane = pane_index == 0 ? result.vectorscope_data.left : result.vectorscope_data.right;
  if (hit_target) {
    const size_t idx = static_cast<size_t>(hdr_vectorscope::bin_index_from_grid(cb, cr));
    pane.bins[idx] = kSentinelCount;
    pane.valid_total += kSentinelCount;
  }
  return result;
}

void test_vectorscope_reference_center_hit_miss(VectorscopePresentationHarness& harness, const int drawable_w, const int drawable_h, const int pane_index, const int cb, const int cr, const AVColorTransferCharacteristic left_trc,
                                              const AVColorTransferCharacteristic right_trc) {
  SDL_Renderer* renderer = harness.renderer;
  const float window_scale = vectorscope_window_scale(renderer, &harness.presentation);
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> hit_surface{harness.capture(make_vectorscope_hit_miss_result(true, pane_index, cb, cr, left_trc, right_trc))};
  int mx = 0;
  int my = 0;
  int layout_w = drawable_w;
  int layout_h = drawable_h;
  if (!SDL_GetRenderOutputSize(renderer, &layout_w, &layout_h)) {
    layout_w = hit_surface->w;
    layout_h = hit_surface->h;
  }
  marker_drawable_coords(renderer, layout_w, layout_h, pane_index, cb, cr, mx, my, window_scale);
  const auto luma_at = [](SDL_Surface* surface, const int x, const int y) {
    Uint8 r = 0;
    Uint8 g = 0;
    Uint8 b = 0;
    if (!SDL_ReadSurfacePixel(surface, x, y, &r, &g, &b, nullptr)) {
      return 0;
    }
    return std::max({static_cast<int>(r), static_cast<int>(g), static_cast<int>(b)});
  };
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> miss_surface{harness.capture(make_vectorscope_hit_miss_result(false, pane_index, cb, cr, left_trc, right_trc))};
  const int plot_y0 = header_band_bottom(renderer, hit_surface.get(), window_scale);
  const int plot_y1 = footer_band_top(renderer, hit_surface.get(), window_scale);
  int best_increase = 0;
  for (int dy = -3; dy <= 3; ++dy) {
    for (int dx = -3; dx <= 3; ++dx) {
      const int x = mx + dx;
      const int y = my + dy;
      if (y < plot_y0 || y >= plot_y1) {
        continue;
      }
      Uint8 hr = 0;
      Uint8 hg = 0;
      Uint8 hb = 0;
      Uint8 mr = 0;
      Uint8 mg = 0;
      Uint8 mb = 0;
      if (!SDL_ReadSurfacePixel(hit_surface.get(), x, y, &hr, &hg, &hb, nullptr)) {
        continue;
      }
      if (!SDL_ReadSurfacePixel(miss_surface.get(), x, y, &mr, &mg, &mb, nullptr)) {
        continue;
      }
      if (is_reference_marker_pixel(hr, hg, hb) || is_reference_marker_pixel(mr, mg, mb)) {
        continue;
      }
      best_increase = std::max(best_increase, luma_at(hit_surface.get(), x, y) - luma_at(miss_surface.get(), x, y));
    }
  }
  check(best_increase >= 45, "reference target hit must brighten the same SDL coordinates as miss");
}

void run_vectorscope_hit_miss_case(const int window_w, const int window_h, const int drawable_w, const int drawable_h, const int pane_index, const int cb, const int cr, const AVColorTransferCharacteristic left_trc,
                                   const AVColorTransferCharacteristic right_trc) {
  (void)window_w;
  (void)window_h;
  VectorscopePresentationHarness harness{drawable_w, drawable_h};
  test_vectorscope_reference_center_hit_miss(harness, drawable_w, drawable_h, pane_index, cb, cr, left_trc, right_trc);
}

hdr_scope_job::NativeHdrVectorscopeResult make_minimal_vectorscope_preview() {
  hdr_scope_job::NativeHdrVectorscopeResult result;
  result.ok = true;
  result.vectorscope_data_valid = true;
  result.left_trc = AVCOL_TRC_SMPTE2084;
  result.right_trc = AVCOL_TRC_ARIB_STD_B67;
  result.vectorscope_data.left.availability = hdr_vectorscope::PaneAvailability::Supported;
  result.vectorscope_data.left.ensure_bins();
  result.vectorscope_data.left.bins[0] = 1;
  result.vectorscope_data.left.valid_total = 1;
  result.vectorscope_data.right = result.vectorscope_data.left;
  return result;
}

void test_vectorscope_sdl_reference_center_stays_clear() {
  const auto pq_markers = hdr_vectorscope::reference_markers_for_transfer(AVCOL_TRC_SMPTE2084);
  const auto hlg_markers = hdr_vectorscope::reference_markers_for_transfer(AVCOL_TRC_ARIB_STD_B67);
  run_vectorscope_hit_miss_case(160, 240, 320, 240, 0, 107, 54, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67);
  run_vectorscope_hit_miss_case(160, 110, 320, 110, 0, pq_markers[2].cb, pq_markers[2].cr, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67);
  run_vectorscope_hit_miss_case(160, 110, 320, 110, 1, hlg_markers[2].cb, hlg_markers[2].cr, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67);
}

void test_vectorscope_default_reference_key_readable() {
  VectorscopePresentationHarness harness{1024, 256};
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{harness.capture(make_minimal_vectorscope_preview())};
  static const SDL_Color kMarkerColors[6] = {
      {255, 72, 72, 255}, {72, 255, 96, 255}, {72, 140, 255, 255},
      {72, 240, 255, 255}, {255, 72, 255, 255}, {255, 232, 72, 255},
  };
  for (const int pane_index : {0, 1}) {
    const AVColorTransferCharacteristic trc = pane_index == 0 ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
    const float window_scale = vectorscope_window_scale(harness.renderer, &harness.presentation);
    check_pane_reference_glyphs(harness.renderer, surface.get(), pane_index, trc, kMarkerColors, window_scale, true);
  }
}

void test_vectorscope_compact_reference_key_readable() {
  static const SDL_Color kMarkerColors[6] = {
      {255, 72, 72, 255},
      {72, 255, 96, 255},
      {72, 140, 255, 255},
      {72, 240, 255, 255},
      {255, 72, 255, 255},
      {255, 232, 72, 255},
  };
  for (const int pane_h : {110, 120, 240}) {
    VectorscopePresentationHarness harness{320, pane_h};
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{harness.capture(make_minimal_vectorscope_preview())};
    for (const int pane_index : {0, 1}) {
      const AVColorTransferCharacteristic trc = pane_index == 0 ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
      const auto markers = hdr_vectorscope::reference_markers_for_transfer(trc);
      const float window_scale = vectorscope_window_scale(harness.renderer, &harness.presentation);
      check_pane_reference_glyphs(harness.renderer, surface.get(), pane_index, trc, kMarkerColors, window_scale, true);
      for (const auto& marker : markers) {
        int mx = 0;
        int my = 0;
        marker_drawable_coords(harness.renderer, surface->w, surface->h, pane_index, marker.cb, marker.cr, mx, my, window_scale);
        Uint8 r = 0;
        Uint8 g = 0;
        Uint8 b = 0;
        check(SDL_ReadSurfacePixel(surface.get(), mx, my, &r, &g, &b, nullptr), "read marker center");
        const bool overlay_text = (is_ui_text_pixel(r, g, b) || is_signal_legend_pixel(r, g, b)) && !is_reference_marker_pixel(r, g, b);
        check(!overlay_text, "compact key layout must keep marker centers clear in SDL output");
      }
    }
  }
}

void test_vectorscope_scaled_drawable_reference_key_readable() {
  static const SDL_Color kMarkerColors[6] = {
      {255, 72, 72, 255},
      {72, 255, 96, 255},
      {72, 140, 255, 255},
      {72, 240, 255, 255},
      {255, 72, 255, 255},
      {255, 232, 72, 255},
  };
  VectorscopePresentationHarness harness{640, 240};
  harness.presentation.set_label_display_scale_override(2.0F);
  const float native_scale = vectorscope_window_scale(harness.renderer, nullptr);
  check(native_scale <= 1.01F, "headless dummy video does not report HiDPI; override must drive the 2x layout");
  const float effective_scale = harness.presentation.label_display_scale(harness.renderer);
  check(std::abs(effective_scale - 2.0F) < 0.01F, "2x vectorscope glyph test must exercise display scale 2");
  check(scope_label_font_size_for_scale(effective_scale) == 32, "2x vectorscope glyph test must rasterize 32pt labels");
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{harness.capture(make_minimal_vectorscope_preview())};
  check(surface->w == 640 && surface->h == 240, "2x drawable must match configured pixel size");
  for (const int pane_index : {0, 1}) {
    const AVColorTransferCharacteristic trc = pane_index == 0 ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
    check_pane_reference_glyphs(harness.renderer, surface.get(), pane_index, trc, kMarkerColors, effective_scale, true);
  }
}

void test_vectorscope_compact_marker_centers_avoid_text() {
  VectorscopePresentationHarness harness{320, 240};
  std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{harness.capture(make_minimal_vectorscope_preview())};
  for (const int pane_index : {0, 1}) {
    const AVColorTransferCharacteristic trc = pane_index == 0 ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
    const auto markers = hdr_vectorscope::reference_markers_for_transfer(trc);
    for (const auto& marker : markers) {
      int mx = 0;
      int my = 0;
      const float window_scale = vectorscope_window_scale(harness.renderer, &harness.presentation);
      marker_drawable_coords(harness.renderer, surface->w, surface->h, pane_index, marker.cb, marker.cr, mx, my, window_scale);
      Uint8 r = 0;
      Uint8 g = 0;
      Uint8 b = 0;
      check(SDL_ReadSurfacePixel(surface.get(), mx, my, &r, &g, &b, nullptr), "read marker center");
      check(!is_ui_text_pixel(r, g, b), "compact layout must not paint UI text on BT.2111 marker centers");
    }
  }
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
    test_vectorscope_sdl_reference_center_stays_clear();
    test_vectorscope_compact_marker_centers_avoid_text();
    test_vectorscope_compact_reference_key_readable();
    test_vectorscope_scaled_drawable_reference_key_readable();
    test_vectorscope_default_reference_key_readable();
    std::puts("test_hdr_scope_resize: OK");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    result = EXIT_FAILURE;
  }
  TTF_Quit();
  SDL_Quit();
  return result;
}
