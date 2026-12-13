#include "hdr_vectorscope_presentation.h"
#include "hdr_scope_waveform_result.h"
#include "font_selection.h"
#include "hdr_luminance_waveform.h"
#include "hdr_metadata.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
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
    throw std::runtime_error(std::string("Create HDR vectorscope label: ") + SDL_GetError());
  }
  return texture;
}

LabelTexture make_wrapped_label(SDL_Renderer* renderer, TTF_Font* font, const char* text, SDL_Color color, const int wrap_width) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{TTF_RenderText_Blended_Wrapped(font, text, 0, color, wrap_width), SDL_DestroySurface};
  LabelTexture texture{surface ? SDL_CreateTextureFromSurface(renderer, surface.get()) : nullptr};
  if (!texture) {
    throw std::runtime_error(std::string("Create HDR vectorscope wrapped label: ") + SDL_GetError());
  }
  return texture;
}

}  // namespace

SDL_Color marker_label_color(const size_t index) {
  static const SDL_Color kColors[6] = {
      {255, 72, 72, 255},
      {72, 255, 96, 255},
      {72, 140, 255, 255},
      {72, 240, 255, 255},
      {255, 72, 255, 255},
      {255, 232, 72, 255},
  };
  return kColors[index < 6 ? index : 0];
}

struct HdrVectorscopePresentation::LabelTextures {
  int font_size{0};
  std::array<LabelTexture, 2> sides;
  LabelTexture no_samples;
  LabelTexture cb_axis;
  LabelTexture cr_axis;
  std::array<AVColorTransferCharacteristic, 2> side_marker_trc{{AVCOL_TRC_UNSPECIFIED, AVCOL_TRC_UNSPECIFIED}};
  std::array<LabelTexture, 2> side_bar_legend;
  std::array<std::array<LabelTexture, 6>, 2> side_markers{};
  std::array<std::string, 2> unavailable_text;
  std::array<int, 2> unavailable_wrap_width{};
  std::array<LabelTexture, 2> unavailable_labels;
};

namespace {

float blended_label_height(TTF_Font* font, const char* text) {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{TTF_RenderText_Blended(font, text, 0, SDL_Color{220, 220, 220, 255}), SDL_DestroySurface};
  return surface ? static_cast<float>(surface->h) : static_cast<float>(TTF_GetFontHeight(font));
}

struct OverlayChrome {
  float header_h{0.0F};
  float footer_h{0.0F};
  float plot_area_h{0.0F};
  int plot_bitmap_side{1};
};

OverlayChrome measure_overlay_chrome_from_font(const int drawable_w, const int drawable_h, const int font_size, TTF_Font* font, const bool reserve_footer) {
  OverlayChrome chrome;
  const float pad = std::max(6.0F, font_size * 0.375F);
  const float cr_h = font != nullptr ? blended_label_height(font, "Cr ↑") : static_cast<float>(font_size);
  const float cb_h = font != nullptr ? blended_label_height(font, "Cb →") : static_cast<float>(font_size);
  const float side_h = font != nullptr ? blended_label_height(font, "L") : static_cast<float>(font_size);
  const float key_label_h = font != nullptr ? blended_label_height(font, "R") : static_cast<float>(font_size);
  const float max_legend_h =
      font != nullptr ? std::max(blended_label_height(font, "HLG75"), blended_label_height(font, "PQ58")) : static_cast<float>(font_size);
  const float header_row_h = std::max({cr_h, cb_h, side_h, max_legend_h});
  chrome.header_h = pad + header_row_h + pad;
  chrome.footer_h = reserve_footer ? pad + key_label_h + pad : 0.0F;
  chrome.plot_area_h = std::max(1.0F, static_cast<float>(drawable_h) - chrome.header_h - chrome.footer_h);
  chrome.plot_bitmap_side = hdr_vectorscope::plot_bitmap_side_for_pane(drawable_w, drawable_h, chrome.header_h, chrome.footer_h);
  return chrome;
}

}  // namespace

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
  vectorscope_data_ = std::move(result.vectorscope_data);
  vectorscope_data_valid_ = true;
  left_trc_ = result.left_trc;
  right_trc_ = result.right_trc;
  title_suffix_ = std::move(result.title_suffix);
  labels_.reset();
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

void HdrVectorscopePresentation::set_label_display_scale_override(const float scale) {
  label_display_scale_override_ = scale > 0.0F ? scale : 0.0F;
  labels_.reset();
  request_repaint();
}

float HdrVectorscopePresentation::label_display_scale(SDL_Renderer* renderer) const {
  if (label_display_scale_override_ > 0.0F) {
    return label_display_scale_override_;
  }
  SDL_Window* window = renderer != nullptr ? SDL_GetRenderWindow(renderer) : nullptr;
  return window != nullptr ? SDL_GetWindowDisplayScale(window) : 1.0F;
}

std::string HdrVectorscopePresentation::title() const {
  std::string result = "Vectorscope (HDR BT.2020 Cb/Cr)";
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
      out_h = texture_height_ > 0 ? texture_height_ : 240;
    }
    const float window_scale = label_display_scale(renderer);
    const int font_size = std::max(16, static_cast<int>(std::lround(16.0F * window_scale)));
    const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR vectorscope labels"), TTF_CloseFont};
    const bool reserve_footer = (vectorscope_data_valid_ && hdr_vectorscope::pane_renders_reference_overlay(vectorscope_data_.left)) ||
                                (vectorscope_data_valid_ && hdr_vectorscope::pane_renders_reference_overlay(vectorscope_data_.right));
    const OverlayChrome chrome = measure_overlay_chrome_from_font(out_w, out_h, font_size, font.get(), reserve_footer);
    const int pane_side = chrome.plot_bitmap_side;
    hdr_luminance_waveform::HstackLayout layout;
    std::string ignored_title;
    if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(vectorscope_data_, pane_side, pane_side, pending_rgb_, layout, ignored_title, left_trc_, right_trc_)) {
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
  const float window_scale = label_display_scale(renderer);
  const int font_size = std::max(16, static_cast<int>(std::lround(16.0F * window_scale)));
  const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR vectorscope labels"), TTF_CloseFont};

  const auto ensure_side_markers = [&](const size_t side, const AVColorTransferCharacteristic trc) {
    const hdr_vectorscope::PaneVectorscope& pane = (side == 0) ? vectorscope_data_.left : vectorscope_data_.right;
    if (!vectorscope_data_valid_ || !hdr_vectorscope::pane_renders_reference_overlay(pane) || !hdr_metadata::is_native_hdr_transfer(trc)) {
      labels_->side_marker_trc[side] = AVCOL_TRC_UNSPECIFIED;
      labels_->side_bar_legend[side].reset();
      for (auto& marker : labels_->side_markers[side]) {
        marker.reset();
      }
      return;
    }
    if (labels_->side_marker_trc[side] == trc) {
      return;
    }
    const auto markers = hdr_vectorscope::reference_markers_for_transfer(trc);
    for (size_t i = 0; i < markers.size(); ++i) {
      labels_->side_markers[side][i] = make_label(renderer, font.get(), markers[i].label, marker_label_color(i));
    }
    const char* legend = trc == AVCOL_TRC_ARIB_STD_B67 ? "HLG75" : "PQ58";
    labels_->side_bar_legend[side] = make_label(renderer, font.get(), legend, {200, 220, 200, 255});
    labels_->side_marker_trc[side] = trc;
  };

  if (!labels_ || labels_->font_size != font_size) {
    auto labels = std::make_unique<LabelTextures>();
    labels->sides[0] = make_label(renderer, font.get(), "L", {255, 160, 160, 255});
    labels->sides[1] = make_label(renderer, font.get(), "R", {160, 160, 255, 255});
    labels->no_samples = make_label(renderer, font.get(), "no samples", {180, 180, 180, 255});
    labels->cb_axis = make_label(renderer, font.get(), "Cb →", {220, 220, 220, 255});
    labels->cr_axis = make_label(renderer, font.get(), "Cr ↑", {220, 220, 220, 255});
    labels->font_size = font_size;
    labels_ = std::move(labels);
    ensure_side_markers(0, left_trc_);
    ensure_side_markers(1, right_trc_);
  } else {
    ensure_side_markers(0, left_trc_);
    ensure_side_markers(1, right_trc_);
  }

  const float h = static_cast<float>(drawable_h);
  const float source_pane_w = static_cast<float>(texture_width_ / 2);
  const float pane_w = drawable_w / 2.0F;
  const float pad = std::max(6.0F, font_size * 0.375F);
  const float plot_source_w = std::max(1.0F, source_pane_w);
  const float plot_dst_w = std::max(1.0F, pane_w);
  const bool reserve_footer = vectorscope_data_valid_ && (hdr_vectorscope::pane_renders_reference_overlay(vectorscope_data_.left) ||
                                                          hdr_vectorscope::pane_renders_reference_overlay(vectorscope_data_.right));
  const OverlayChrome chrome = measure_overlay_chrome_from_font(drawable_w, drawable_h, font_size, font.get(), reserve_footer);
  const float header_h = chrome.header_h;
  const float footer_h = chrome.footer_h;
  const float plot_area_h = chrome.plot_area_h;
  const float header_row_h = header_h - 2.0F * pad;
  const float cr_h = labels_->cr_axis ? static_cast<float>(labels_->cr_axis->h) : static_cast<float>(font_size);
  const float cb_h = labels_->cb_axis ? static_cast<float>(labels_->cb_axis->h) : static_cast<float>(font_size);
  const float side_h = labels_->sides[0] ? static_cast<float>(labels_->sides[0]->h) : static_cast<float>(font_size);
  const float top_reserved = header_h;
  const float plot_uniform_scale = std::min(plot_dst_w / plot_source_w, plot_area_h / static_cast<float>(texture_height_));

  for (size_t side = 0; side < labels_->sides.size(); ++side) {
    const float pane_x = side * pane_w;
    const AVColorTransferCharacteristic trc = (side == 0) ? left_trc_ : right_trc_;
    const SDL_FRect src{side * source_pane_w, 0.0F, plot_source_w, static_cast<float>(texture_height_)};
    const float dst_w = plot_source_w * plot_uniform_scale;
    const float dst_h = static_cast<float>(texture_height_) * plot_uniform_scale;
    const SDL_FRect dst{pane_x + (plot_dst_w - dst_w) / 2.0F, top_reserved + (plot_area_h - dst_h) / 2.0F, dst_w, dst_h};
    if (!SDL_RenderTexture(renderer, texture_, &src, &dst)) {
      throw std::runtime_error(std::string("Render HDR vectorscope: ") + SDL_GetError());
    }

    const hdr_vectorscope::PaneVectorscope& pane = (side == 0) ? vectorscope_data_.left : vectorscope_data_.right;
    const float pane_left = pane_x;
    const float pane_right = pane_left + plot_dst_w;

    const auto draw_label = [&](const LabelTexture& label, const float left, const float top) {
      const SDL_FRect rect{std::round(left), std::round(top), static_cast<float>(label->w), static_cast<float>(label->h)};
      if (!SDL_RenderTexture(renderer, label.get(), nullptr, &rect)) {
        throw std::runtime_error(std::string("Render HDR vectorscope label: ") + SDL_GetError());
      }
    };

    if (pane.availability == hdr_vectorscope::PaneAvailability::Unsupported) {
      const std::string reason = pane.unavailable_reason.empty() ? std::string("unavailable") : pane.unavailable_reason;
      const int wrap_w = std::max(32, static_cast<int>(plot_dst_w - 2.0F * pad));
      if (labels_->unavailable_text[side] != reason || labels_->unavailable_wrap_width[side] != wrap_w) {
        labels_->unavailable_labels[side] = make_wrapped_label(renderer, font.get(), reason.c_str(), {220, 120, 120, 255}, wrap_w);
        labels_->unavailable_text[side] = reason;
        labels_->unavailable_wrap_width[side] = wrap_w;
      }
      const LabelTexture& reason_label = labels_->unavailable_labels[side];
      const float reason_w = static_cast<float>(reason_label->w);
      const float reason_x = pane_left + std::max(pad, (plot_dst_w - std::min(reason_w, plot_dst_w - 2.0F * pad)) / 2.0F);
      const float reason_y = std::max(pad, (h - reason_label->h) / 2.0F);
      const int clip_h = std::max(0, static_cast<int>(h) - static_cast<int>(2.0F * pad));
      const int clip_x = static_cast<int>(std::floor(pane_left + pad));
      const int clip_y = static_cast<int>(std::floor(pad));
      const int clip_w = static_cast<int>(std::floor(std::max(1.0F, plot_dst_w - 2.0F * pad)));
      const SDL_Rect clip{clip_x, clip_y, clip_w, clip_h};
      const bool clip_was_enabled = SDL_RenderClipEnabled(renderer);
      SDL_Rect prior_clip{};
      if (clip_was_enabled) {
        SDL_GetRenderClipRect(renderer, &prior_clip);
      }
      SDL_SetRenderClipRect(renderer, &clip);
      draw_label(reason_label, reason_x, reason_y);
      if (clip_was_enabled) {
        SDL_SetRenderClipRect(renderer, &prior_clip);
      } else {
        SDL_SetRenderClipRect(renderer, nullptr);
      }
      continue;
    } else if (pane.valid_total == 0 && labels_->no_samples) {
      draw_label(labels_->no_samples, pane_left + (plot_dst_w - labels_->no_samples->w) / 2.0F, h / 2.0F - labels_->no_samples->h / 2.0F);
    }

    if (!vectorscope_data_valid_) {
      continue;
    }

    const float side_w = labels_->sides[side] ? static_cast<float>(labels_->sides[side]->w) : 0.0F;
    const float legend_h = labels_->side_bar_legend[side] ? static_cast<float>(labels_->side_bar_legend[side]->h) : 0.0F;
    const float header_base_y = pad;
    if (labels_->cr_axis) {
      draw_label(labels_->cr_axis, pane_x + pad, header_base_y + (header_row_h - cr_h) / 2.0F);
    }
    if (labels_->cb_axis) {
      const float cb_x = pane_x + pad + (labels_->cr_axis ? static_cast<float>(labels_->cr_axis->w) + 4.0F : 0.0F);
      draw_label(labels_->cb_axis, cb_x, header_base_y + (header_row_h - cb_h) / 2.0F);
    }
    if (hdr_vectorscope::pane_renders_reference_overlay(pane) && labels_->side_bar_legend[side]) {
      const float legend_w = static_cast<float>(labels_->side_bar_legend[side]->w);
      const float legend_x = pane_x + pane_w - pad - side_w - 4.0F - legend_w;
      draw_label(labels_->side_bar_legend[side], legend_x, header_base_y + (header_row_h - legend_h) / 2.0F);
    }
    if (labels_->sides[side]) {
      draw_label(labels_->sides[side], pane_x + pane_w - pad - side_w, header_base_y + (header_row_h - side_h) / 2.0F);
    }

    if (hdr_vectorscope::pane_renders_reference_overlay(pane) && footer_h > 0.0F) {
      const auto markers = hdr_vectorscope::reference_markers_for_transfer(trc);
      const float label_h = labels_->side_markers[side][0] ? static_cast<float>(labels_->side_markers[side][0]->h) : static_cast<float>(font_size);
      const float footer_top = h - footer_h;
      const float markers_y = footer_top + pad + (footer_h - pad - label_h) / 2.0F;
      const float key_left = pane_left + pad;
      const float key_right = pane_right - pad;
      const float slot_w = (key_right - key_left) / static_cast<float>(markers.size());
      for (size_t i = 0; i < markers.size(); ++i) {
        if (!labels_->side_markers[side][i]) {
          continue;
        }
        const float label_w = static_cast<float>(labels_->side_markers[side][i]->w);
        const float slot_center = key_left + (static_cast<float>(i) + 0.5F) * slot_w;
        draw_label(labels_->side_markers[side][i], slot_center - label_w / 2.0F, markers_y);
      }
    }
  }
}