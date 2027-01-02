#include "hdr_scope_presentation.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include "font_selection.h"
#include "hdr_scope_channels.h"

namespace hdr_scope {

void Canvas::prepare(SDL_Renderer* output, int w, int h) {
  renderer = output;

  const float scale = SDL_GetWindowDisplayScale(SDL_GetRenderWindow(renderer));
  const int size = std::max(14, static_cast<int>(std::lround(14 * scale)));

  if (size != font_size) {
    labels_.clear();
    font_.reset(open_ui_font_at_size({}, EmbeddedFont::SourceCodePro, size, "HDR scope labels"));

    font_size = size;
  }

  // Peak readings can change every frame. Bound the cache even on long videos.
  if (labels_.size() > 128) {
    labels_.clear();
  }

  pane_w = w / 2;
  height = h;
  pad = font_size / 2;
  header_h = h >= 4 * font_size && pane_w >= 3 * font_size ? 2 * font_size : 0;

  if (header_h) {
    fill(0, 0, w, header_h, {17, 21, 27, 255});
  }

  fill(pane_w, 0, 1, h, {57, 64, 74, 255});
}

SDL_Texture* Canvas::label(const std::string& text) {
  auto& value = labels_[text];

  if (!value) {
    const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface{TTF_RenderText_Blended(font_.get(), text.c_str(), 0, {255, 255, 255, 255}), SDL_DestroySurface};
    value.reset(surface ? SDL_CreateTextureFromSurface(renderer, surface.get()) : nullptr);

    if (!value) {
      throw std::runtime_error(std::string("Create HDR scope label: ") + SDL_GetError());
    }
  }

  return value.get();
}

int Canvas::width(const std::string& text) {
  return text.empty() ? 0 : label(text)->w;
}

void Canvas::text(const std::string& text, int x, int center_y, SDL_Color color) {
  if (text.empty()) {
    return;
  }

  SDL_Texture* texture = label(text);
  const SDL_FRect rect{static_cast<float>(x), static_cast<float>(center_y - texture->h / 2), static_cast<float>(texture->w), static_cast<float>(texture->h)};

  if (!SDL_SetTextureColorMod(texture, color.r, color.g, color.b) || !SDL_RenderTexture(renderer, texture, nullptr, &rect)) {
    throw std::runtime_error(std::string("Render HDR scope label: ") + SDL_GetError());
  }
}

void Canvas::fill(int x, int y, int w, int h, SDL_Color color) {
  const SDL_FRect rect{static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h)};

  SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, 255);
  SDL_RenderFillRect(renderer, &rect);
}

void Canvas::header(int side, const std::string& source, const std::string& detail, const Readout& status, const std::string& short_detail) {
  if (!header_h) {
    if (status.warning) {
      fill(side * pane_w, 0, std::min(pad, pane_w), std::min(pad, height), kWarning);
    }

    return;
  }

  const int y = header_h / 2;
  int x = side * pane_w + pad * 2;
  int right = (side + 1) * pane_w - pad * 2;

  text(side ? "R" : "L", x, y, side ? SDL_Color{164, 174, 255, 255} : SDL_Color{255, 157, 157, 255});
  x += width("L") + pad * 2;

  const bool crowded = x + width(source) + 2 * pad + width(status.text) > right;
  std::string reading = crowded && !status.compact.empty() ? status.compact : status.text;

  if (x + width(reading) > right && status.warning) {
    reading = "!";
  }

  if (x + width(reading) <= right) {
    right -= width(reading);
    text(reading, right, y, status.warning ? kWarning : status.color);
    right -= pad * 2;
  }

  if (x + width(source) <= right) {
    text(source, x, y);
    x += width(source) + pad * 2;

    if (x + width(detail) <= right) {
      text(detail, x, y, kMuted);
    } else if (x + width(short_detail) <= right) {
      text(short_detail, x, y, kMuted);
    }
  }
}

void Canvas::centered(int side, const std::string& message, SDL_Color color) {
  if (width(message) + 2 * pad < pane_w && height - header_h > font_size) {
    text(message, side * pane_w + (pane_w - width(message)) / 2, (height + header_h) / 2, color);
  }
}

void Canvas::legend(const hdr_scope_job::ChannelLayout& layout, int center_x, int center_y, int first, int end) {
  int total = (end - first - 1) * pad;

  for (int c = first; c < end; ++c) {
    total += width(channel(layout, c).name);
  }

  int x = center_x - total / 2;

  for (int c = first; c < end; ++c) {
    const auto name = channel(layout, c).name;
    text(name, x, center_y, channel_color(layout, c));
    x += width(name) + pad;
  }
}

void OverlayRects::draw(Canvas& canvas, const hdr_scope_job::ChannelLayout& layout, float intensity) {
  for (unsigned mask = 1; mask < groups_.size(); ++mask) {
    auto& rects = groups_[mask];

    if (!rects.empty()) {
      const auto color = overlay_color(layout, mask);
      SDL_SetRenderDrawColor(canvas.renderer, std::lround(color.r * intensity), std::lround(color.g * intensity), std::lround(color.b * intensity), 255);
      SDL_RenderFillRects(canvas.renderer, rects.data(), static_cast<int>(rects.size()));
      rects.clear();
    }
  }
}

const std::array<SignalTick, 5>& signal_ticks(bool chroma) {
  static constexpr std::array<SignalTick, 5> luma{{{0, "0"}, {1, "1"}, {0.5F, "0.5"}, {0.25F, "0.25"}, {0.75F, "0.75"}}};
  static constexpr std::array<SignalTick, 5> diff{{{0, "−0.5"}, {1, "+0.5"}, {0.5F, "0"}, {0.25F, "−0.25"}, {0.75F, "+0.25"}}};

  return chroma ? diff : luma;
}

const char* transfer_label(AVColorTransferCharacteristic trc, ScopeColorMode mode) {
  return mode == ScopeColorMode::Yuv && hdr_color::is_sdr_comparison_transfer(trc) ? "SDR → PQ" : hdr_color::native_hdr_transfer_label(trc);
}

std::string channel_label(const hdr_scope_job::ChannelLayout& layout, bool compact) {
  if (layout.mode == ScopeColorMode::Luminance) {
    return compact ? "nits" : "Luminance (nits)";
  }

  const bool rgb = layout.mode == ScopeColorMode::Rgb;
  const std::string name = layout.count() == 1 ? channel(layout, 0).name : rgb ? "RGB" : "Y′CbCr";

  return compact ? name : name + (rgb ? " (nits)" : " (signal)");
}

SDL_Color channel_color(const hdr_scope_job::ChannelLayout& layout, int plot) {
  if (layout.mode == ScopeColorMode::Luminance) {
    return kBlue;
  }

  const auto color = channel(layout, plot);

  return {color.r, color.g, color.b, 255};
}

std::string format_nits(int nits) {
  std::string value = std::to_string(nits);

  if (value.size() > 3) {
    value.insert(value.size() - 3, ",");
  }

  return value;
}

std::vector<NitsTick> nits_ticks(int max_nits) {
  std::vector<NitsTick> ticks{{static_cast<float>(max_nits), format_nits(max_nits)}};

  for (const auto& tick : hdr_luminance_waveform::kAxisTicks) {
    if (tick.nits < max_nits) {
      ticks.push_back({tick.nits, tick.label});
    }
  }

  return ticks;
}

bool TickSpace::reserve(int start, int size, int gap) {
  for (const auto& range : used_) {
    if (start < range.second + gap && start + size + gap > range.first) {
      return false;
    }
  }

  used_.emplace_back(start, start + size);
  return true;
}

void Presentation::set_preview(bool valid) {
  valid_ = valid;
  request_repaint();
}

void Presentation::set_visible(bool visible) {
  if (visible_ != visible) {
    visible_ = visible;
    request_repaint();
  }
}

void Presentation::present(SDL_Renderer* renderer, int drawable_w, int drawable_h) {
  // Compose at physical pixel resolution. Only the final opaque copy touches
  // the window, even if uploading labels or traces flushes SDL's draw queue.
  if (!back_buffer_ || back_buffer_->w != drawable_w || back_buffer_->h != drawable_h) {
    back_buffer_.reset(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, drawable_w, drawable_h));

    if (back_buffer_ && !SDL_SetTextureBlendMode(back_buffer_.get(), SDL_BLENDMODE_NONE)) {
      back_buffer_.reset();
    }
  }

  // Fall back to SDL's window back buffer if a render target is unavailable.
  const bool buffered = back_buffer_ && SDL_SetRenderTarget(renderer, back_buffer_.get());

  try {
    if (!SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255) || !SDL_RenderClear(renderer)) {
      throw std::runtime_error(std::string("Clear HDR scope: ") + SDL_GetError());
    }

    if (visible_ && valid_) {
      canvas_.prepare(renderer, drawable_w, drawable_h);
      draw(canvas_);
    }
  } catch (...) {
    if (buffered) {
      SDL_SetRenderTarget(renderer, nullptr);
    }

    throw;
  }

  if (buffered && (!SDL_SetRenderTarget(renderer, nullptr) || !SDL_RenderTexture(renderer, back_buffer_.get(), nullptr, nullptr))) {
    throw std::runtime_error(std::string("Copy HDR scope: ") + SDL_GetError());
  }

  needs_repaint_ = false;
}

}  // namespace hdr_scope
