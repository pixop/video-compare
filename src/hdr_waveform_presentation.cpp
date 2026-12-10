#include "hdr_waveform_presentation.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_luminance_waveform.h"
#include "font_selection.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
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
    throw std::runtime_error(std::string("Create HDR waveform label: ") + SDL_GetError());
  }
  return texture;
}
}  // namespace

struct HdrWaveformPresentation::LabelTextures {
  int font_size{0};
  int max_tick_width{0};
  int plot_height{0};
  std::array<int, kAxisTicks.size()> rows{};
  std::array<LabelTexture, kAxisTicks.size()> ticks;
  std::array<LabelTexture, 2> sides;
};

HdrWaveformPresentation::HdrWaveformPresentation() = default;

HdrWaveformPresentation::~HdrWaveformPresentation() {
  if (texture_) {
    SDL_DestroyTexture(texture_);
  }
}

void HdrWaveformPresentation::apply(hdr_scope_job::NativeHdrWaveformResult&& result) {
  if (!result.ok) {
    return;
  }
  pending_rgb_ = std::move(result.rgb);
  pending_width_ = result.width;
  pending_height_ = result.height;
  title_suffix_ = std::move(result.title_suffix);
  request_repaint();
}

void HdrWaveformPresentation::clear_preview() {
  pending_rgb_.clear();
  pending_width_ = 0;
  pending_height_ = 0;
  title_suffix_.clear();
  valid_texture_ = false;
  request_repaint();
}

void HdrWaveformPresentation::set_updating(const bool updating) {
  if (updating_ != updating) {
    updating_ = updating;
    request_repaint();
  }
}

void HdrWaveformPresentation::set_visible(const bool visible) {
  if (visible_ != visible) {
    visible_ = visible;
    request_repaint();
  }
}

std::string HdrWaveformPresentation::title() const {
  std::string result = "Waveform (HDR WIP live)";
  if (!title_suffix_.empty()) {
    result += " — " + title_suffix_;
    if (updating_) {
      result += " [updating]";
    }
  } else if (updating_) {
    result += " — WIP live [updating]";
  }
  return result;
}

SDL_Texture* HdrWaveformPresentation::texture_for_present(SDL_Renderer* renderer) {
  needs_repaint_ = false;
  if (!visible_) {
    valid_texture_ = false;
    return nullptr;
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
        throw std::runtime_error(std::string("SDL_CreateTexture (HDR waveform): ") + SDL_GetError());
      }
      if (texture_) {
        SDL_DestroyTexture(texture_);
      }
      texture_ = next;
      texture_width_ = pending_width_;
      texture_height_ = pending_height_;
    }
    if (!SDL_UpdateTexture(texture_, nullptr, pending_rgb_.data(), pending_width_ * 3)) {
      throw std::runtime_error(std::string("SDL_UpdateTexture (HDR waveform): ") + SDL_GetError());
    }
    pending_rgb_.clear();
    valid_texture_ = true;
  }
  return valid_texture_ ? texture_ : nullptr;
}

void HdrWaveformPresentation::draw(SDL_Renderer* renderer, const int drawable_w, const int drawable_h) {
  // Keep text at display size rather than stretching it with the worker bitmap.
  const float scale = SDL_GetWindowDisplayScale(SDL_GetRenderWindow(renderer));
  const int font_size = std::max(16, static_cast<int>(std::lround(16.0F * scale)));
  if (!labels_ || labels_->font_size != font_size) {
    auto labels = std::make_unique<LabelTextures>();
    const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{
        open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR waveform labels"), TTF_CloseFont};
    for (size_t i = 0; i < kAxisTicks.size(); ++i) {
      labels->ticks[i] = make_label(renderer, font.get(), kAxisTicks[i].label, {240, 240, 240, 255});
      labels->max_tick_width = std::max(labels->max_tick_width, labels->ticks[i]->w);
    }
    labels->sides[0] = make_label(renderer, font.get(), "L", {255, 160, 160, 255});
    labels->sides[1] = make_label(renderer, font.get(), "R", {160, 160, 255, 255});
    labels->font_size = font_size;
    labels_ = std::move(labels);
  }
  if (labels_->plot_height != texture_height_) {
    const int plot_h = std::max(1, texture_height_ - kPlotBottomLegend - kPlotTopMargin);
    for (size_t i = 0; i < kAxisTicks.size(); ++i) {
      labels_->rows[i] = pq_spaced_plot_y(kAxisTicks[i].nits, kPlotTopMargin, plot_h);
    }
    labels_->plot_height = texture_height_;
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
    // Crop the empty raster gutter so the rendered gutter can have a fixed display width.
    const SDL_FRect src{side * source_pane_w + source_gutter, 0.0F, source_pane_w - source_gutter, static_cast<float>(texture_height_)};
    const SDL_FRect dst{pane_x + gutter, 0.0F, pane_w - gutter, h};
    if (!SDL_RenderTexture(renderer, texture_, &src, &dst)) {
      throw std::runtime_error(std::string("Render HDR waveform: ") + SDL_GetError());
    }
    if (!show_axis) {
      continue;
    }

    const auto draw_label = [&](const LabelTexture& label, const float right, const float top) {
      const SDL_FRect rect{std::round(right - label->w), std::round(top), static_cast<float>(label->w), static_cast<float>(label->h)};
      if (!SDL_RenderTexture(renderer, label.get(), nullptr, &rect)) {
        throw std::runtime_error(std::string("Render HDR waveform label: ") + SDL_GetError());
      }
    };
    float previous_bottom = 0.0F;
    // Render top-to-bottom and skip crowded labels rather than shrinking the text.
    for (size_t i = kAxisTicks.size(); i-- > 0;) {
      const auto& tick = labels_->ticks[i];
      if (h < tick->h + 2 * pad) {
        break;
      }
      const float y = (labels_->rows[i] + 0.5F) * h / texture_height_;
      const float top = std::max(pad, std::min(y - tick->h / 2.0F, h - tick->h - pad));
      if (top >= previous_bottom + 2.0F) {
        draw_label(tick, pane_x + gutter - pad, top);
        previous_bottom = top + tick->h;
      }
    }
    if (h >= labels_->sides[side]->h + 2 * pad) {
      draw_label(labels_->sides[side], pane_x + pane_w - pad, pad);
    }
  }
}
