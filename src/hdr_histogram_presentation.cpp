#include "hdr_histogram_presentation.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_waveform.h"
#include "font_selection.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace {
using namespace hdr_luminance_waveform;

struct TextureDeleter {
  void operator()(SDL_Texture* texture) const { SDL_DestroyTexture(texture); }
};
using LabelTexture = std::unique_ptr<SDL_Texture, TextureDeleter>;

LabelTexture make_label(SDL_Renderer* renderer, TTF_Font* font, const char* text, SDL_Color color) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{TTF_RenderText_Blended(font, text, 0, color), SDL_DestroySurface};
  LabelTexture texture{surface ? SDL_CreateTextureFromSurface(renderer, surface.get()) : nullptr};
  if (!texture) {
    throw std::runtime_error(std::string("Create HDR histogram label: ") + SDL_GetError());
  }
  return texture;
}

int nits_tick_plot_x(const float nits, const int plot_x, const int plot_w) {
  const float pq = hdr_color::linear_nits_to_pq_signal(std::max(0.0F, std::min(nits, kFixedAxisMaxNits)));
  return plot_x + static_cast<int>(std::lround(pq * static_cast<float>(plot_w - 1)));
}
}  // namespace

std::string format_hdr_histogram_percent_tick(const float percent) {
  // All supported ceiling/quarter ticks are exactly representable and have at
  // most two fractional digits. General format retains them without trailing zeros.
  char text[16];
  std::snprintf(text, sizeof(text), "%g%%", static_cast<double>(percent));
  return text;
}

struct HdrHistogramPresentation::LabelTextures {
  int font_size{0};
  int max_tick_width{0};
  int plot_height{0};
  float ceiling{100.0F};
  std::array<LabelTexture, kAxisTicks.size()> nits_ticks;
  std::array<LabelTexture, 4> percent_ticks;
  std::array<LabelTexture, 2> sides;
  LabelTexture no_samples;
};

HdrHistogramPresentation::HdrHistogramPresentation() = default;

HdrHistogramPresentation::~HdrHistogramPresentation() {
  if (texture_) {
    SDL_DestroyTexture(texture_);
  }
}

void HdrHistogramPresentation::apply(hdr_scope_job::NativeHdrHistogramResult&& result) {
  if (!result.ok || !result.histogram_data_valid) {
    return;
  }
  histogram_data_ = result.histogram_data;
  histogram_data_valid_ = true;
  left_trc_ = result.left_trc;
  right_trc_ = result.right_trc;
  percent_ceiling_ = result.percent_axis_ceiling;
  title_suffix_ = std::move(result.title_suffix);
  pending_rgb_.clear();
  pending_width_ = 0;
  pending_height_ = 0;
  request_repaint();
}

void HdrHistogramPresentation::clear_preview() {
  histogram_data_ = {};
  histogram_data_valid_ = false;
  pending_rgb_.clear();
  pending_width_ = 0;
  pending_height_ = 0;
  percent_ceiling_ = 100.0F;
  title_suffix_.clear();
  valid_texture_ = false;
  request_repaint();
}

void HdrHistogramPresentation::set_updating(const bool updating) {
  if (updating_ != updating) {
    updating_ = updating;
    request_repaint();
  }
}

void HdrHistogramPresentation::set_visible(const bool visible) {
  if (visible_ != visible) {
    visible_ = visible;
    request_repaint();
  }
}

std::string HdrHistogramPresentation::title() const {
  std::string result = "Histogram (HDR luminance)";
  if (!title_suffix_.empty()) {
    result += " — " + title_suffix_;
    if (updating_) {
      result += " [updating]";
    }
  } else if (updating_) {
    result += " [updating]";
  }
  return result;
}

SDL_Texture* HdrHistogramPresentation::texture_for_present(SDL_Renderer* renderer) {
  needs_repaint_ = false;
  if (!visible_) {
    valid_texture_ = false;
    return nullptr;
  }
  if (histogram_data_valid_) {
    int out_w = 0;
    int out_h = 0;
    if (!SDL_GetRenderOutputSize(renderer, &out_w, &out_h) || out_w <= 0 || out_h <= 0) {
      out_w = texture_width_ > 0 ? texture_width_ : 640;
      out_h = texture_height_ > 0 ? texture_height_ : 240;
    }
    const int pane_w = std::max(1, out_w / 2);
    hdr_luminance_waveform::HstackLayout layout;
    std::string ignored_title;
    if (!hdr_luminance_histogram::build_hstack_histogram_bitmap(histogram_data_, pane_w, out_h, pending_rgb_, layout, ignored_title, left_trc_, right_trc_)) {
      valid_texture_ = false;
      return nullptr;
    }
    pending_width_ = layout.out_width;
    pending_height_ = layout.out_height;
  }
  if (!pending_rgb_.empty()) {
    if (!texture_ || texture_width_ != pending_width_ || texture_height_ != pending_height_) {
      const SDL_PropertiesID props = SDL_CreateProperties();
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_RGB24);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, pending_width_);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, pending_height_);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
      SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB);
      SDL_Texture* next = SDL_CreateTextureWithProperties(renderer, props);
      SDL_DestroyProperties(props);
      if (!next) {
        throw std::runtime_error(std::string("SDL_CreateTexture (HDR histogram): ") + SDL_GetError());
      }
      if (texture_) {
        SDL_DestroyTexture(texture_);
      }
      texture_ = next;
      texture_width_ = pending_width_;
      texture_height_ = pending_height_;
    }
    if (!SDL_UpdateTexture(texture_, nullptr, pending_rgb_.data(), pending_width_ * 3)) {
      throw std::runtime_error(std::string("SDL_UpdateTexture (HDR histogram): ") + SDL_GetError());
    }
    pending_rgb_.clear();
    valid_texture_ = true;
  }
  return valid_texture_ ? texture_ : nullptr;
}

void HdrHistogramPresentation::draw(SDL_Renderer* renderer, const int drawable_w, const int drawable_h) {
  const float scale = SDL_GetWindowDisplayScale(SDL_GetRenderWindow(renderer));
  const int font_size = std::max(16, static_cast<int>(std::lround(16.0F * scale)));
  const int plot_h = std::max(1, texture_height_ - kPlotBottomLegend - kPlotTopMargin);
  const int plot_w = std::max(1, texture_width_ / 2 - kDefaultAxisLabelMargin - 4);

  if (!labels_ || labels_->font_size != font_size || labels_->ceiling != percent_ceiling_ || labels_->plot_height != texture_height_) {
    auto labels = std::make_unique<LabelTextures>();
    const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR histogram labels"), TTF_CloseFont};
    for (size_t i = 0; i < kAxisTicks.size(); ++i) {
      labels->nits_ticks[i] = make_label(renderer, font.get(), kAxisTicks[i].label, {240, 240, 240, 255});
    }
    std::array<float, 4> pct_values{{percent_ceiling_, percent_ceiling_ / 2.0F, percent_ceiling_ / 4.0F, 0.0F}};
    for (size_t i = 0; i < labels->percent_ticks.size(); ++i) {
      const auto label = format_hdr_histogram_percent_tick(pct_values[i]);
      labels->percent_ticks[i] = make_label(renderer, font.get(), label.c_str(), {240, 240, 240, 255});
      labels->max_tick_width = std::max(labels->max_tick_width, labels->percent_ticks[i]->w);
    }
    labels->sides[0] = make_label(renderer, font.get(), "L", {255, 160, 160, 255});
    labels->sides[1] = make_label(renderer, font.get(), "R", {160, 160, 255, 255});
    labels->no_samples = make_label(renderer, font.get(), "no samples", {180, 180, 180, 255});
    labels->font_size = font_size;
    labels->ceiling = percent_ceiling_;
    labels->plot_height = texture_height_;
    labels_ = std::move(labels);
  }

  const float h = static_cast<float>(drawable_h);
  const float source_pane_w = static_cast<float>(texture_width_ / 2);
  const float pane_w = drawable_w / 2.0F;
  const float pad = std::max(6.0F, font_size * 0.375F);
  const float axis_w = labels_->max_tick_width + pad * 2.0F;
  const float source_gutter = std::min(static_cast<float>(kDefaultAxisLabelMargin - kAxisTickWidth), source_pane_w - 1.0F);
  const bool show_axis = pane_w >= axis_w + 2.0F * font_size;
  const float gutter = show_axis ? axis_w : std::min(axis_w, pane_w / 4.0F);

  for (size_t side = 0; side < labels_->sides.size(); ++side) {
    const float pane_x = side * pane_w;
    const SDL_FRect src{side * source_pane_w + source_gutter, 0.0F, source_pane_w - source_gutter, static_cast<float>(texture_height_)};
    const SDL_FRect dst{pane_x + gutter, 0.0F, pane_w - gutter, h};
    if (!SDL_RenderTexture(renderer, texture_, &src, &dst)) {
      throw std::runtime_error(std::string("Render HDR histogram: ") + SDL_GetError());
    }

    const hdr_luminance_histogram::PaneHistogram& pane = (side == 0) ? histogram_data_.left : histogram_data_.right;
    if (pane.valid_total == 0 && labels_->no_samples) {
      const SDL_FRect rect{pane_x + gutter + (pane_w - gutter - labels_->no_samples->w) / 2.0F, h / 2.0F - labels_->no_samples->h / 2.0F, static_cast<float>(labels_->no_samples->w),
                         static_cast<float>(labels_->no_samples->h)};
      if (!SDL_RenderTexture(renderer, labels_->no_samples.get(), nullptr, &rect)) {
        throw std::runtime_error(std::string("Render HDR histogram empty label: ") + SDL_GetError());
      }
    }

    if (!show_axis) {
      continue;
    }

    const auto draw_label = [&](const LabelTexture& label, const float left, const float top) {
      const SDL_FRect rect{std::round(left), std::round(top), static_cast<float>(label->w), static_cast<float>(label->h)};
      if (!SDL_RenderTexture(renderer, label.get(), nullptr, &rect)) {
        throw std::runtime_error(std::string("Render HDR histogram label: ") + SDL_GetError());
      }
    };

    for (size_t i = 0; i < labels_->percent_ticks.size(); ++i) {
      const float pct = (i == 0) ? percent_ceiling_ : (i == 1) ? percent_ceiling_ / 2.0F : (i == 2) ? percent_ceiling_ / 4.0F : 0.0F;
      const float frac = (percent_ceiling_ > 0.0F) ? (pct / percent_ceiling_) : 0.0F;
      const float y = (kPlotTopMargin + (1.0F - frac) * static_cast<float>(plot_h - 1)) * h / texture_height_;
      const float top = std::max(pad, std::min(y - labels_->percent_ticks[i]->h / 2.0F, h - labels_->percent_ticks[i]->h - pad));
      draw_label(labels_->percent_ticks[i], pane_x + pad, top);
    }

    const float plot_left = pane_x + gutter;
    const float plot_right = pane_x + pane_w - pad;
    const float scale_x = (pane_w - gutter) / (source_pane_w - source_gutter);
    const auto tick_x = [&](const size_t tick_index) {
      const float x_source = static_cast<float>(kDefaultAxisLabelMargin + nits_tick_plot_x(kAxisTicks[tick_index].nits, 0, plot_w));
      return plot_left + (x_source - source_gutter) * scale_x;
    };

    draw_label(labels_->nits_ticks[0], plot_left, h - labels_->nits_ticks[0]->h - pad);
    const float right_x = tick_x(kAxisTicks.size() - 1);
    draw_label(labels_->nits_ticks[kAxisTicks.size() - 1], right_x - labels_->nits_ticks[kAxisTicks.size() - 1]->w, h - labels_->nits_ticks[kAxisTicks.size() - 1]->h - pad);

    float previous_right = plot_left + labels_->nits_ticks[0]->w + 2.0F;
    const float last_left = right_x - labels_->nits_ticks[kAxisTicks.size() - 1]->w - 2.0F;
    for (size_t i = 1; i + 1 < kAxisTicks.size(); ++i) {
      const auto& tick = labels_->nits_ticks[i];
      const float x = tick_x(i);
      if (x < previous_right + tick->w / 2.0F) {
        continue;
      }
      if (x + tick->w / 2.0F > last_left) {
        continue;
      }
      draw_label(tick, x - tick->w / 2.0F, h - tick->h - pad);
      previous_right = x + tick->w / 2.0F;
    }

    if (h >= labels_->sides[side]->h + 2 * pad) {
      draw_label(labels_->sides[side], pane_x + pane_w - pad - labels_->sides[side]->w, pad);
    }
  }
}