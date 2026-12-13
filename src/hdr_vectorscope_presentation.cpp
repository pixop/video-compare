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
      {255, 120, 120, 255},
      {120, 255, 140, 255},
      {120, 180, 255, 255},
      {120, 240, 255, 255},
      {255, 120, 255, 255},
      {255, 240, 120, 255},
  };
  return kColors[index < 6 ? index : 0];
}

bool rects_overlap(const float ax, const float ay, const float aw, const float ah, const float bx, const float by, const float bw, const float bh) {
  return ax < bx + bw && ax + aw > bx && ay < by + bh && ay + ah > by;
}

bool label_overlaps_plot(const float lx, const float ly, const float lw, const float lh, const SDL_FRect& dst, const float plot_bottom) {
  const float plot_h = std::max(0.0F, plot_bottom - dst.y);
  return rects_overlap(lx, ly, lw, lh, dst.x, dst.y, dst.w, plot_h);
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
    const int pane_w = std::max(1, out_w / 2);
    hdr_luminance_waveform::HstackLayout layout;
    std::string ignored_title;
    if (!hdr_vectorscope::build_hstack_vectorscope_bitmap(vectorscope_data_, pane_w, out_h, pending_rgb_, layout, ignored_title, left_trc_, right_trc_)) {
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
  const float window_scale = SDL_GetWindowDisplayScale(SDL_GetRenderWindow(renderer));
  const int font_size = std::max(16, static_cast<int>(std::lround(16.0F * window_scale)));
  const std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font{open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, font_size, "HDR vectorscope labels"), TTF_CloseFont};

  const auto ensure_side_markers = [&](const size_t side, const AVColorTransferCharacteristic trc) {
    if (!hdr_metadata::is_native_comparison_transfer(trc)) {
      labels_->side_marker_trc[side] = AVCOL_TRC_UNSPECIFIED;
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
  const float source_gutter = std::min(static_cast<float>(kDefaultAxisLabelMargin - kAxisTickWidth), source_pane_w - 1.0F);
  const float plot_source_w = std::max(1.0F, source_pane_w - source_gutter);
  const float gutter = std::min(static_cast<float>(kDefaultAxisLabelMargin), pane_w / 4.0F);
  const float plot_dst_w = std::max(1.0F, pane_w - gutter);
  const float plot_uniform_scale = std::min(plot_dst_w / plot_source_w, h / static_cast<float>(texture_height_));

  for (size_t side = 0; side < labels_->sides.size(); ++side) {
    const float pane_x = side * pane_w;
    const AVColorTransferCharacteristic trc = (side == 0) ? left_trc_ : right_trc_;
    const SDL_FRect src{side * source_pane_w + source_gutter, 0.0F, plot_source_w, static_cast<float>(texture_height_)};
    const float dst_w = plot_source_w * plot_uniform_scale;
    const float dst_h = static_cast<float>(texture_height_) * plot_uniform_scale;
    const SDL_FRect dst{pane_x + gutter + (plot_dst_w - dst_w) / 2.0F, (h - dst_h) / 2.0F, dst_w, dst_h};
    if (!SDL_RenderTexture(renderer, texture_, &src, &dst)) {
      throw std::runtime_error(std::string("Render HDR vectorscope: ") + SDL_GetError());
    }

    const hdr_vectorscope::PaneVectorscope& pane = (side == 0) ? vectorscope_data_.left : vectorscope_data_.right;
    const hdr_vectorscope::PanePlotGeometry plot_geom = hdr_vectorscope::pane_plot_geometry(texture_width_ / 2, texture_height_);
    const float pane_left = pane_x + gutter;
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
    } else if (pane.valid_total == 0 && labels_->no_samples) {
      draw_label(labels_->no_samples, pane_left + (plot_dst_w - labels_->no_samples->w) / 2.0F, h / 2.0F - labels_->no_samples->h / 2.0F);
    } else if (hdr_metadata::is_native_comparison_transfer(trc)) {
      const auto markers = hdr_vectorscope::reference_markers_for_transfer(trc);
      const float side_w = labels_->sides[side] ? static_cast<float>(labels_->sides[side]->w) : 0.0F;
      const float bottom_reserved = pad + (labels_->cb_axis ? static_cast<float>(labels_->cb_axis->h) + pad : 0.0F);
      const float plot_bottom = dst.y + dst_h;
      const float legend_w = labels_->side_bar_legend[side] ? static_cast<float>(labels_->side_bar_legend[side]->w) : 0.0F;
      const float legend_h = labels_->side_bar_legend[side] ? static_cast<float>(labels_->side_bar_legend[side]->h) : 0.0F;
      bool defer_signal_legend = false;
      if (labels_->side_bar_legend[side]) {
        const float legend_y = pad + (labels_->cr_axis ? static_cast<float>(labels_->cr_axis->h) + 2.0F : 0.0F);
        float legend_x = pane_x + pane_w - pad - side_w - legend_w - 4.0F;
        if (legend_x < pane_x + pad) {
          legend_x = pane_x + pad;
        }
        if (!label_overlaps_plot(legend_x, legend_y, legend_w, legend_h, dst, plot_bottom)) {
          draw_label(labels_->side_bar_legend[side], legend_x, legend_y);
        } else {
          defer_signal_legend = true;
        }
      }
      const float label_h = labels_->side_markers[side][0] ? static_cast<float>(labels_->side_markers[side][0]->h) : static_cast<float>(font_size);
      const float swatch = std::max(4.0F, label_h - 4.0F);
      float max_label_w = 0.0F;
      for (size_t i = 0; i < markers.size(); ++i) {
        if (labels_->side_markers[side][i]) {
          max_label_w = std::max(max_label_w, static_cast<float>(labels_->side_markers[side][i]->w));
        }
      }
      const float entry_w = swatch + 2.0F + max_label_w;
      const float key_width = pane_right - pane_left - 2.0F * pad;
      const float key_row_h = label_h;
      float key_y = plot_bottom + pad;
      bool key_row_below = key_y + key_row_h <= h - bottom_reserved;
      if (!key_row_below) {
        key_y = h - bottom_reserved - key_row_h - pad;
        key_row_below = key_y >= plot_bottom;
      }
      const float key_row_gap = 2.0F;
      const bool key_row_fits = key_row_below && key_width >= entry_w * static_cast<float>(markers.size());
      const float gutter_w = std::max(0.0F, dst.x - pane_left - pad);
      const bool key_in_gutter = !key_row_fits && gutter_w >= entry_w;
      int key_cols = key_row_fits ? 6 : 0;
      float markers_start_x = pane_left + pad;
      float markers_start_y = key_y;
      float usable_key_w = key_width;
      const float band_two_rows = key_row_h * 2.0F + key_row_gap;
      bool key_two_row = false;
      if (!key_row_fits && !key_in_gutter && key_width >= entry_w * 3.0F) {
        float two_row_y = plot_bottom + pad;
        if (two_row_y + band_two_rows > h - bottom_reserved) {
          two_row_y = h - bottom_reserved - band_two_rows - pad;
        }
        if (two_row_y + band_two_rows <= h - bottom_reserved && two_row_y >= plot_bottom - 1.0F) {
          key_y = two_row_y;
          key_two_row = true;
          key_cols = 3;
          markers_start_y = key_y;
        }
      }
      if (defer_signal_legend && labels_->side_bar_legend[side]) {
        float legend_y = markers_start_y;
        if (key_cols > 0 && key_width >= legend_w + 4.0F + entry_w * static_cast<float>(key_cols)) {
          draw_label(labels_->side_bar_legend[side], pane_left + pad, legend_y);
          markers_start_x = pane_left + pad + legend_w + 4.0F;
          usable_key_w = key_width - legend_w - 4.0F;
        } else {
          legend_y = std::max(plot_bottom + pad, h - bottom_reserved - legend_h - pad);
          if (!label_overlaps_plot(pane_left + pad, legend_y, legend_w, legend_h, dst, plot_bottom)) {
            draw_label(labels_->side_bar_legend[side], pane_left + pad, legend_y);
          }
        }
      }
      const float ring_inset = std::max(5.0F, 4.0F * plot_uniform_scale);
      for (size_t i = 0; i < markers.size(); ++i) {
        if (!labels_->side_markers[side][i]) {
          continue;
        }
        const SDL_Color color = marker_label_color(i);
        const float label_w = static_cast<float>(labels_->side_markers[side][i]->w);
        float slot_x = pane_left + pad;
        float slot_y = key_y;
        if (key_row_fits) {
          const float slot = usable_key_w / static_cast<float>(markers.size());
          slot_x = markers_start_x + static_cast<float>(i) * slot + std::max(0.0F, (slot - entry_w) / 2.0F);
          slot_y = markers_start_y;
        } else if (key_two_row) {
          const int col = static_cast<int>(i) % 3;
          const int row = static_cast<int>(i) / 3;
          const float slot = usable_key_w / 3.0F;
          slot_x = markers_start_x + static_cast<float>(col) * slot + std::max(0.0F, (slot - entry_w) / 2.0F);
          slot_y = markers_start_y + static_cast<float>(row) * (key_row_h + key_row_gap);
        } else if (key_in_gutter) {
          slot_x = pane_left + pad;
          const float row_step = (dst_h - label_h) / std::max(1.0F, static_cast<float>(markers.size() - 1));
          slot_y = dst.y + static_cast<float>(i) * row_step;
        } else {
          const int col = static_cast<int>(i) % 3;
          const int row = static_cast<int>(i) / 3;
          const float slot = key_width / 3.0F;
          slot_x = pane_left + pad + static_cast<float>(col) * slot + std::max(0.0F, (slot - entry_w) / 2.0F);
          slot_y = markers_start_y + static_cast<float>(row) * (key_row_h + key_row_gap);
        }
        const SDL_FRect swatch_rect{std::floor(slot_x), std::floor(slot_y), swatch, swatch};
        SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, 255);
        SDL_RenderFillRect(renderer, &swatch_rect);
        const float label_x = slot_x + swatch + 2.0F;
        const float label_y = slot_y;
        const int px = (markers[i].cb * std::max(0, plot_geom.plot_w - 1)) / (hdr_vectorscope::kAxisBins - 1);
        const int py = (markers[i].cr * std::max(0, plot_geom.plot_h - 1)) / (hdr_vectorscope::kAxisBins - 1);
        const float bitmap_x = static_cast<float>(plot_geom.plot_x + px);
        const float bitmap_y = static_cast<float>(plot_geom.plot_y + py);
        const float mx = dst.x + (bitmap_x - source_gutter) * plot_uniform_scale;
        const float my = dst.y + bitmap_y * plot_uniform_scale;
        const bool label_in_plot =
            label_x + label_w > dst.x && label_x < dst.x + dst_w && label_y + label_h > dst.y && label_y < plot_bottom;
        const float marker_guard = std::max(4.0F, plot_uniform_scale * 2.0F);
        const bool label_over_marker =
            rects_overlap(label_x, label_y, label_w, label_h, mx - marker_guard, my - marker_guard, marker_guard * 2.0F, marker_guard * 2.0F);
        if (!label_in_plot && !label_over_marker) {
          draw_label(labels_->side_markers[side][i], label_x, label_y);
        }
        const bool key_outside_plot = key_in_gutter || key_row_fits || key_two_row || slot_y + label_h <= dst.y - 1.0F || slot_y >= plot_bottom + 1.0F || slot_x + entry_w <= dst.x - 1.0F;
        if (key_outside_plot) {
          const float anchor_x = slot_x + swatch * 0.5F;
          const float anchor_y = slot_y + swatch * 0.5F;
          const float dx = mx - anchor_x;
          const float dy = my - anchor_y;
          const float len = std::sqrt(dx * dx + dy * dy);
          if (len > ring_inset + 2.0F) {
            SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, 160);
            SDL_RenderLine(renderer, anchor_x, anchor_y, mx - (dx / len) * ring_inset, my - (dy / len) * ring_inset);
          }
        }
      }
    }

    if (labels_->cb_axis) {
      draw_label(labels_->cb_axis, pane_x + gutter, h - labels_->cb_axis->h - pad);
    }
    if (labels_->cr_axis) {
      draw_label(labels_->cr_axis, pane_x + pad, pad);
    }
    if (labels_->sides[side] && h >= labels_->sides[side]->h + 2 * pad) {
      draw_label(labels_->sides[side], pane_x + pane_w - pad - static_cast<float>(labels_->sides[side]->w), pad);
    }
  }
}