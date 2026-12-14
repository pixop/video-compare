#include "hdr_vectorscope_presentation.h"
#include "hdr_scope_waveform_result.h"
#include "font_selection.h"
#include "hdr_luminance_waveform.h"
#include "hdr_vectorscope.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
struct TextureDeleter {
  void operator()(SDL_Texture* texture) const { SDL_DestroyTexture(texture); }
};
using OwnedTexture = std::unique_ptr<SDL_Texture, TextureDeleter>;

OwnedTexture make_label(SDL_Renderer* renderer, TTF_Font* font, const char* text, SDL_Color color) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{TTF_RenderText_Blended(font, text, 0, color), SDL_DestroySurface};
  OwnedTexture texture{surface ? SDL_CreateTextureFromSurface(renderer, surface.get()) : nullptr};
  if (!texture) {
    throw std::runtime_error(std::string("Create HDR vectorscope label: ") + SDL_GetError());
  }
  return texture;
}

void draw_label(SDL_Renderer* renderer, const OwnedTexture& label, const float x, const float y, const float available_w) {
  if (available_w <= 0.0F) {
    return;
  }
  const float scale = std::min(1.0F, available_w / label->w);
  const SDL_FRect rect{x, y, label->w * scale, label->h * scale};
  if (!SDL_RenderTexture(renderer, label.get(), nullptr, &rect)) {
    throw std::runtime_error(std::string("Render HDR vectorscope label: ") + SDL_GetError());
  }
}
}  // namespace

struct HdrVectorscopePresentation::LabelTextures {
  int font_size{0};
  int pad{0};
  std::array<OwnedTexture, 2> sides;
  OwnedTexture no_samples;
  OwnedTexture unavailable;
  OwnedTexture axes;
  std::array<OwnedTexture, 3> footer;

  int header_height() const { return 2 * pad + std::max(axes->h, sides[0]->h); }

  int footer_height() const {
    int height = 2 * pad;
    for (const auto& line : footer) {
      height += line->h;
    }
    return height;
  }
};

HdrVectorscopePresentation::HdrVectorscopePresentation() = default;

HdrVectorscopePresentation::~HdrVectorscopePresentation() {
  if (texture_) {
    SDL_DestroyTexture(texture_);
  }
}

void HdrVectorscopePresentation::apply(hdr_scope_job::NativeHdrVectorscopeResult&& result) {
  if (!result.ok || !result.vectorscope_data) {
    return;
  }
  vectorscope_data_ = std::move(result.vectorscope_data);
  title_suffix_ = std::move(result.title_suffix);
  raster_dirty_ = true;
  request_repaint();
}

void HdrVectorscopePresentation::clear_preview() {
  vectorscope_data_.reset();
  title_suffix_.clear();
  request_repaint();
}

void HdrVectorscopePresentation::set_updating(const bool updating) {
  if (updating_ != updating) {
    updating_ = updating;
    request_repaint();
  }
}

void HdrVectorscopePresentation::set_visible(const bool visible) {
  if (visible_ != visible) {
    visible_ = visible;
    request_repaint();
  }
}

std::string HdrVectorscopePresentation::title() const {
  std::string result = "Vectorscope (HDR BT.2020 Cb/Cr signal)";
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

SDL_Texture* HdrVectorscopePresentation::texture_for_present(SDL_Renderer* renderer) {
  needs_repaint_ = false;
  if (!visible_ || !vectorscope_data_) {
    return nullptr;
  }
  int out_w = 0;
  int out_h = 0;
  if (!SDL_GetCurrentRenderOutputSize(renderer, &out_w, &out_h) || out_w < 2 || out_h <= 0) {
    return nullptr;
  }
  update_labels(renderer);
  const int pane_w = out_w / 2;
  const int label_height = labels_->header_height() + labels_->footer_height();
  const int min_plot_h = std::min(pane_w, 2 * labels_->header_height());
  // Keep the plot visible even when the window is too short to fit the labels.
  const int plot_h = (out_h >= label_height + min_plot_h) ? out_h - label_height : out_h;
  const bool size_changed = texture_width_ != 2 * pane_w || texture_height_ != plot_h;
  if (!raster_dirty_ && !size_changed) {
    return texture_;
  }

  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::string ignored_title;
  if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(*vectorscope_data_, pane_w, plot_h, rgb, layout, ignored_title)) {
    return nullptr;
  }
  OwnedTexture next;
  if (size_changed) {
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_RGB24);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, layout.out_width);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, layout.out_height);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
    SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB);
    next.reset(SDL_CreateTextureWithProperties(renderer, props));
    SDL_DestroyProperties(props);
    if (!next) {
      throw std::runtime_error(std::string("SDL_CreateTexture (HDR vectorscope): ") + SDL_GetError());
    }
  }
  if (!SDL_UpdateTexture(next ? next.get() : texture_, nullptr, rgb.data(), layout.out_width * 3)) {
    throw std::runtime_error(std::string("SDL_UpdateTexture (HDR vectorscope): ") + SDL_GetError());
  }
  if (next) {
    if (texture_) {
      SDL_DestroyTexture(texture_);
    }
    texture_ = next.release();
    texture_width_ = layout.out_width;
    texture_height_ = layout.out_height;
  }
  raster_dirty_ = false;
  return texture_;
}

void HdrVectorscopePresentation::update_labels(SDL_Renderer* renderer) {
  const float scale = SDL_GetWindowDisplayScale(SDL_GetRenderWindow(renderer));
  const int font_size = std::max(14, static_cast<int>(std::lround(14.0F * scale)));
  if (labels_ && labels_->font_size == font_size) {
    return;
  }
  auto labels = std::make_unique<LabelTextures>();
  const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR vectorscope labels"), TTF_CloseFont};
  labels->sides[0] = make_label(renderer, font.get(), "L", {255, 160, 160, 255});
  labels->sides[1] = make_label(renderer, font.get(), "R", {160, 160, 255, 255});
  labels->no_samples = make_label(renderer, font.get(), "no samples", {180, 180, 180, 255});
  labels->unavailable = make_label(renderer, font.get(), "unavailable", {200, 120, 120, 255});
  labels->axes = make_label(renderer, font.get(), "+Cb →   +Cr ↑", {220, 220, 220, 255});
  labels->footer[0] = make_label(renderer, font.get(), "signal Cb/Cr (not appearance match)", {170, 170, 170, 255});
  labels->footer[1] = make_label(renderer, font.get(), "Gold: BT.2111-2 75% HLG / 58% PQ", {220, 180, 60, 255});
  labels->footer[2] = make_label(renderer, font.get(), "58% PQ: native and SDR-derived", {220, 180, 60, 255});
  labels->font_size = font_size;
  labels->pad = std::max(6, static_cast<int>(std::lround(font_size * 0.375F)));
  labels_ = std::move(labels);
}

void HdrVectorscopePresentation::draw(SDL_Renderer* renderer, const int drawable_w, const int drawable_h) {
  const bool show_labels = drawable_h > texture_height_;
  const float plot_x = static_cast<float>((drawable_w - texture_width_) / 2);
  const float plot_y = show_labels ? static_cast<float>(labels_->header_height()) : 0.0F;
  const float plot_h = static_cast<float>(texture_height_);
  // The raster already contains the letterboxed square plots in drawable pixels.
  const SDL_FRect dst{plot_x, plot_y, static_cast<float>(texture_width_), plot_h};
  if (!SDL_RenderTexture(renderer, texture_, nullptr, &dst)) {
    throw std::runtime_error(std::string("Render HDR vectorscope: ") + SDL_GetError());
  }

  const float pane_w = static_cast<float>(texture_width_ / 2);
  const float pad = static_cast<float>(labels_->pad);
  for (size_t side = 0; side < labels_->sides.size(); ++side) {
    const float pane_x = plot_x + side * pane_w;
    const auto& pane = (side == 0) ? vectorscope_data_->left : vectorscope_data_->right;
    if (pane.status == hdr_vectorscope::PaneStatus::Unavailable || pane.valid_total == 0) {
      const auto& label = (pane.status == hdr_vectorscope::PaneStatus::Unavailable) ? labels_->unavailable : labels_->no_samples;
      const float width = std::min(static_cast<float>(label->w), pane_w - 2 * pad);
      draw_label(renderer, label, pane_x + (pane_w - width) / 2, plot_y + (plot_h - label->h) / 2, width);
    }
    const auto& label = labels_->sides[side];
    if (show_labels && pane_w >= label->w + 2 * pad) {
      const float side_x = pane_x + pane_w - pad - label->w;
      draw_label(renderer, label, side_x, pad, label->w);
      draw_label(renderer, labels_->axes, pane_x + pad, pad, side_x - pane_x - 2 * pad);
    }
  }

  if (show_labels) {
    float y = plot_y + plot_h + pad;
    for (const auto& line : labels_->footer) {
      draw_label(renderer, line, pad, y, drawable_w - 2 * pad);
      y += line->h;
    }
  }
}
