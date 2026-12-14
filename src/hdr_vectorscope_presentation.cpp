#include "hdr_vectorscope_presentation.h"
#include "hdr_scope_waveform_result.h"
#include "font_selection.h"
#include "hdr_luminance_waveform.h"
#include "hdr_vectorscope.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace {
struct TextureDeleter {
  void operator()(SDL_Texture* texture) const { SDL_DestroyTexture(texture); }
};
using LabelTexture = std::unique_ptr<SDL_Texture, TextureDeleter>;

LabelTexture make_label(SDL_Renderer* renderer, TTF_Font* font, const char* text, SDL_Color color) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{TTF_RenderText_Blended(font, text, 0, color), SDL_DestroySurface};
  LabelTexture texture{surface ? SDL_CreateTextureFromSurface(renderer, surface.get()) : nullptr};
  if (!texture) {
    throw std::runtime_error(std::string("Create HDR vectorscope label: ") + SDL_GetError());
  }
  return texture;
}
}  // namespace

struct HdrVectorscopePresentation::LabelTextures {
  int font_size{0};
  int plot_height{0};
  std::array<LabelTexture, 2> sides;
  LabelTexture no_samples;
  LabelTexture unavailable;
  LabelTexture axis_cb;
  LabelTexture axis_cr;
  LabelTexture signal_note;
  LabelTexture refs_note;
};

HdrVectorscopePresentation::HdrVectorscopePresentation() = default;

HdrVectorscopePresentation::~HdrVectorscopePresentation() {
  if (texture_) {
    SDL_DestroyTexture(texture_);
  }
}

void HdrVectorscopePresentation::apply(hdr_scope_job::NativeHdrVectorscopeResult&& result) {
  if (!result.ok || !result.vectorscope_data_valid) {
    return;
  }
  vectorscope_data_ = result.vectorscope_data;
  vectorscope_data_valid_ = true;
  title_suffix_ = std::move(result.title_suffix);
  pending_rgb_.clear();
  pending_width_ = 0;
  pending_height_ = 0;
  request_repaint();
}

void HdrVectorscopePresentation::clear_preview() {
  vectorscope_data_ = {};
  vectorscope_data_valid_ = false;
  pending_rgb_.clear();
  pending_width_ = 0;
  pending_height_ = 0;
  title_suffix_.clear();
  valid_texture_ = false;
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
  if (!visible_) {
    valid_texture_ = false;
    return nullptr;
  }
  if (vectorscope_data_valid_) {
    int out_w = 0;
    int out_h = 0;
    if (!SDL_GetRenderOutputSize(renderer, &out_w, &out_h) || out_w <= 0 || out_h <= 0) {
      out_w = texture_width_ > 0 ? texture_width_ : 640;
      out_h = texture_height_ > 0 ? texture_height_ : 256;
    }
    const int pane_w = std::max(1, out_w / 2);
    hdr_luminance_waveform::HstackLayout layout;
    std::string ignored_title;
    if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(vectorscope_data_, pane_w, out_h, pending_rgb_, layout, ignored_title)) {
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
        throw std::runtime_error(std::string("SDL_CreateTexture (HDR vectorscope): ") + SDL_GetError());
      }
      if (texture_) {
        SDL_DestroyTexture(texture_);
      }
      texture_ = next;
      texture_width_ = pending_width_;
      texture_height_ = pending_height_;
    }
    if (!SDL_UpdateTexture(texture_, nullptr, pending_rgb_.data(), pending_width_ * 3)) {
      throw std::runtime_error(std::string("SDL_UpdateTexture (HDR vectorscope): ") + SDL_GetError());
    }
    pending_rgb_.clear();
    valid_texture_ = true;
  }
  return valid_texture_ ? texture_ : nullptr;
}

void HdrVectorscopePresentation::draw(SDL_Renderer* renderer, const int drawable_w, const int drawable_h) {
  const float scale = SDL_GetWindowDisplayScale(SDL_GetRenderWindow(renderer));
  const int font_size = std::max(14, static_cast<int>(std::lround(14.0F * scale)));

  if (!labels_ || labels_->font_size != font_size || labels_->plot_height != texture_height_) {
    auto labels = std::make_unique<LabelTextures>();
    const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR vectorscope labels"), TTF_CloseFont};
    labels->sides[0] = make_label(renderer, font.get(), "L", {255, 160, 160, 255});
    labels->sides[1] = make_label(renderer, font.get(), "R", {160, 160, 255, 255});
    labels->no_samples = make_label(renderer, font.get(), "no samples", {180, 180, 180, 255});
    labels->unavailable = make_label(renderer, font.get(), "unavailable", {200, 120, 120, 255});
    labels->axis_cb = make_label(renderer, font.get(), "+Cb →", {220, 220, 220, 255});
    labels->axis_cr = make_label(renderer, font.get(), "+Cr ↑", {220, 220, 220, 255});
    labels->signal_note = make_label(renderer, font.get(), "signal Cb/Cr (not appearance match)", {170, 170, 170, 255});
    labels->refs_note = make_label(renderer, font.get(), "gold=BT.2111 bars", {180, 160, 100, 255});
    labels->font_size = font_size;
    labels->plot_height = texture_height_;
    labels_ = std::move(labels);
  }

  const float h = static_cast<float>(drawable_h);
  const float source_pane_w = static_cast<float>(texture_width_ / 2);
  const float pane_w = drawable_w / 2.0F;
  const float pad = std::max(6.0F, font_size * 0.375F);
  const float source_gutter = std::min(static_cast<float>(hdr_luminance_waveform::kDefaultAxisLabelMargin - hdr_luminance_waveform::kAxisTickWidth), source_pane_w - 1.0F);

  for (size_t side = 0; side < labels_->sides.size(); ++side) {
    const float pane_x = side * pane_w;
    const SDL_FRect src{side * source_pane_w + source_gutter, 0.0F, source_pane_w - source_gutter, static_cast<float>(texture_height_)};
    const SDL_FRect dst{pane_x + pad * 2.0F, 0.0F, pane_w - pad * 3.0F, h};
    if (!SDL_RenderTexture(renderer, texture_, &src, &dst)) {
      throw std::runtime_error(std::string("Render HDR vectorscope: ") + SDL_GetError());
    }

    const hdr_vectorscope::PaneVectorscope& pane = (side == 0) ? vectorscope_data_.left : vectorscope_data_.right;
    const auto draw_centered = [&](const LabelTexture& label, const float top) {
      const SDL_FRect rect{pane_x + (pane_w - label->w) / 2.0F, top, static_cast<float>(label->w), static_cast<float>(label->h)};
      if (!SDL_RenderTexture(renderer, label.get(), nullptr, &rect)) {
        throw std::runtime_error(std::string("Render HDR vectorscope label: ") + SDL_GetError());
      }
    };

    if (pane.status == hdr_vectorscope::PaneStatus::Unavailable) {
      draw_centered(labels_->unavailable, h / 2.0F - labels_->unavailable->h / 2.0F);
    } else if (pane.valid_total == 0) {
      draw_centered(labels_->no_samples, h / 2.0F - labels_->no_samples->h / 2.0F);
    }

    if (h >= labels_->sides[side]->h + 2 * pad) {
      const SDL_FRect side_rect{pane_x + pane_w - pad - labels_->sides[side]->w, pad, static_cast<float>(labels_->sides[side]->w), static_cast<float>(labels_->sides[side]->h)};
      if (!SDL_RenderTexture(renderer, labels_->sides[side].get(), nullptr, &side_rect)) {
        throw std::runtime_error(std::string("Render HDR vectorscope side label: ") + SDL_GetError());
      }
    }

    const float bottom = h - pad;
    if (labels_->axis_cb) {
      const SDL_FRect rect{pane_x + pad, bottom - labels_->axis_cb->h, static_cast<float>(labels_->axis_cb->w), static_cast<float>(labels_->axis_cb->h)};
      SDL_RenderTexture(renderer, labels_->axis_cb.get(), nullptr, &rect);
    }
    if (labels_->axis_cr) {
      const SDL_FRect rect{pane_x + pad, pad, static_cast<float>(labels_->axis_cr->w), static_cast<float>(labels_->axis_cr->h)};
      SDL_RenderTexture(renderer, labels_->axis_cr.get(), nullptr, &rect);
    }
  }

  if (labels_->signal_note && labels_->refs_note) {
    const float legend_y = h - labels_->signal_note->h - labels_->refs_note->h - pad;
    const SDL_FRect signal_rect{pad, legend_y, static_cast<float>(labels_->signal_note->w), static_cast<float>(labels_->signal_note->h)};
    const SDL_FRect refs_rect{pad, legend_y + labels_->signal_note->h + 2.0F, static_cast<float>(labels_->refs_note->w), static_cast<float>(labels_->refs_note->h)};
    SDL_RenderTexture(renderer, labels_->signal_note.get(), nullptr, &signal_rect);
    SDL_RenderTexture(renderer, labels_->refs_note.get(), nullptr, &refs_rect);
  }
}