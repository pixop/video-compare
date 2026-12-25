#include "hdr_waveform_presentation.h"
#include "hdr_color.h"
#include "hdr_scope_channels.h"
#include "hdr_luminance_waveform.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace hdr_scope;
using namespace hdr_luminance_waveform;

std::string peak_label(float peak) {
  if (peak >= 16) {
    return "Peak " + format_nits(static_cast<int>(std::lround(peak))) + " nits";
  }
  char text[32];
  std::snprintf(text, sizeof(text), "Peak %.1f nits", static_cast<double>(peak));
  return text;
}
}  // namespace

void HdrWaveformPresentation::draw(Canvas& canvas) {
  if (!result_.rgb.empty()) {
    if (!texture_ || texture_->w != result_.width || texture_->h != result_.height) {
      texture_.reset(SDL_CreateTexture(canvas.renderer, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STREAMING, result_.width, result_.height));
      if (!texture_) {
        throw std::runtime_error(std::string("Create HDR waveform texture: ") + SDL_GetError());
      }
    }
    if (!SDL_UpdateTexture(texture_.get(), nullptr, result_.rgb.data(), result_.width * 3)) {
      throw std::runtime_error(std::string("Upload HDR waveform: ") + SDL_GetError());
    }
    result_.rgb.clear();
  }

  const auto& layout = result_.channels;
  const bool signal = layout.mode == ScopeColorMode::Yuv;
  const int count = layout.count();
  const auto ticks = nits_ticks(options_.max_nits);
  const int pad = canvas.pad;
  int gutter = 0;
  if (signal) {
    gutter = canvas.width("+0.25") + 2 * pad;
  } else {
    for (const auto& tick : ticks) {
      gutter = std::max(gutter, canvas.width(tick.label) + pad * 3);
    }
  }
  // RGB plots share one nit scale. Y′ and signed chroma need distinct rulers.
  const int rulers = signal ? count : 1;
  const bool labels = canvas.header_h && canvas.height >= canvas.header_h + 8 * pad && canvas.pane_w >= rulers * gutter + count * 3 * canvas.font_size;
  const int left = labels ? gutter : 0;
  const int top = canvas.header_h + (labels ? 2 * pad : 0);
  const int gap = count > 1 && canvas.pane_w >= 6 * pad ? pad : 0;
  const int width = (canvas.pane_w - rulers * left - (labels ? 2 * pad : 0) - (count - 1) * gap) / count;
  const int height = canvas.height - top - (labels ? (count > 1 ? 4 : 2) * pad : 0);
  const int columns = texture_->w / (2 * count);
  if (width <= 0 || height <= 0) {
    return;
  }
  for (int side : {0, 1}) {
    const auto& stats = result_.stats[side];
    const bool over = !signal && stats.peak_nits > options_.max_nits;
    std::string status = "No samples";
    if (stats.has_samples && signal) {
      char value[24];
      std::snprintf(value, sizeof(value), layout.index(0) == 0 ? "%.3f" : "%+.3f", static_cast<double>(stats.signal_max));
      status = std::string("Max ") + channel(layout, 0).name + " " + value;
    } else if (stats.has_samples) {
      status = peak_label(stats.peak_nits);
    }
    std::string compact;
    if (over) {
      compact = "> " + format_nits(options_.max_nits) + " nits";
      status = std::lround(stats.peak_nits) == options_.max_nits ? "Peak " + compact : status + "  Off scale";
    }
    canvas.header(side, transfer_label(result_.transfers[side], layout.mode), channel_label(layout), {status, compact, signal ? kMuted : kGold, over}, channel_label(layout, true));
    for (int c = 0; c < count; ++c) {
      const int x = side * canvas.pane_w + left + c * (width + gap + (signal ? left : 0));
      const int offset = c * columns;
      const SDL_FRect src{static_cast<float>(side * count * columns + offset), 0, static_cast<float>(columns), static_cast<float>(texture_->h)};
      const SDL_FRect dst{static_cast<float>(x), static_cast<float>(top), static_cast<float>(width), static_cast<float>(height)};
      if (!SDL_RenderTexture(canvas.renderer, texture_.get(), &src, &dst)) {
        throw std::runtime_error(std::string("Render HDR waveform: ") + SDL_GetError());
      }
      const auto color = layout.mode == ScopeColorMode::Luminance ? kGold : channel_color(layout, c);
      draw_peaks(canvas, stats.peak_rows, offset, columns, dst, color, over);
      if (!labels) {
        continue;
      }
      if (count > 1) {
        const auto* name = channel(layout, c).name;
        canvas.text(name, x + (width - canvas.width(name)) / 2, top + height + 2 * pad, color);
      }
      TickSpace vertical;
      const auto label = [&](int row, const std::string& text, bool reference) {
        const int y = top + static_cast<int>((row + 0.5F) * height / texture_->h);
        if (vertical.reserve(y, canvas.font_size, 0)) {
          canvas.text(text, x - pad - canvas.width(text), y, reference ? kText : kMuted);
        }
      };
      if (signal) {
        for (const auto& tick : signal_ticks(layout.index(c) != 0)) {
          label(std::lround((1 - tick.position) * (texture_->h - 1)), tick.label, tick.position == 0.5F);
        }
      } else if (c == 0) {
        for (const auto& tick : ticks) {
          label(pq_spaced_plot_y(tick.nits, 0, texture_->h, options_.max_nits), tick.label, reference_tick(tick.nits) || tick.nits == options_.max_nits);
        }
      }
    }
  }
}

// Repaint the full-scan envelope at drawable resolution so isolated peaks
// survive when the worker raster is scaled down.
void HdrWaveformPresentation::draw_peaks(Canvas& canvas, const std::vector<int>& rows, int offset, int columns, const SDL_FRect& dst, SDL_Color trace, bool over) {
  const int width = static_cast<int>(dst.w);
  const auto edge = [&](int bin) { return static_cast<int>((static_cast<int64_t>(bin) * width + columns / 2) / columns); };
  const int end = std::min(columns, static_cast<int>(rows.size()) - offset);
  const auto draw = [&](bool overflow) {
    // Distinguish the warning from a red trace at the top of its range.
    const bool rgb_warning = overflow && result_.channels.mode == ScopeColorMode::Rgb;
    const int thickness = std::max(1, canvas.font_size / 10) * (rgb_warning ? 2 : 1);
    peaks_.clear();
    for (int i = 0; i < end;) {
      const int row = rows[offset + i];
      const int first = i++;
      while (i < end && rows[offset + i] == row) {
        ++i;
      }
      if (row == kNoPeak || (row == kPeakAboveRange) != overflow) {
        continue;
      }
      const int x = std::min(width - 1, edge(first));
      const int y = overflow ? 0 : static_cast<int>((row + 0.5F) * dst.h / texture_->h);
      peaks_.push_back({dst.x + x, dst.y + std::max(0, y - thickness / 2), static_cast<float>(std::max(1, edge(i) - x)), static_cast<float>(thickness)});
    }
    const auto color = overflow ? kWarning : trace;
    const float gain = overflow ? 1.0F : options_.intensity;
    if (!peaks_.empty()) {
      SDL_SetRenderDrawColor(canvas.renderer, std::lround(color.r * gain), std::lround(color.g * gain), std::lround(color.b * gain), 255);
      SDL_RenderFillRects(canvas.renderer, peaks_.data(), static_cast<int>(peaks_.size()));
    }
  };
  draw(false);
  if (over) {
    draw(true);
  }
}
