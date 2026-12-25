#include "hdr_waveform_presentation.h"
#include "hdr_color.h"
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

  const auto ticks = nits_ticks(options_.max_nits);
  const int pad = canvas.pad;
  int gutter = 0;
  for (const auto& tick : ticks) {
    gutter = std::max(gutter, canvas.width(tick.label) + pad * 3);
  }
  const bool labels = canvas.header_h && canvas.height >= canvas.header_h + 8 * pad && canvas.pane_w >= gutter + 3 * canvas.font_size;
  const int left = labels ? gutter : 0;
  const int top = canvas.header_h + (labels ? 2 * pad : 0);
  const int width = canvas.pane_w - left - (labels ? 2 * pad : 0);
  const int height = canvas.height - top - (labels ? 2 * pad : 0);
  const int pane_w = texture_->w / 2;
  for (int side : {0, 1}) {
    const int x = side * canvas.pane_w + left;
    const auto& stats = result_.stats[side];
    const bool over = stats.peak_nits > options_.max_nits;
    std::string status = stats.has_samples ? peak_label(stats.peak_nits) : "No samples";
    std::string compact;
    if (over) {
      compact = "> " + format_nits(options_.max_nits) + " nits";
      status = std::lround(stats.peak_nits) == options_.max_nits ? "Peak " + compact : status + "  Off scale";
    }
    canvas.header(side, hdr_color::native_hdr_transfer_label(result_.transfers[side]), "Luminance (nits)", {status, compact, kGold, over}, "nits");
    const SDL_FRect src{static_cast<float>(side * pane_w), 0, static_cast<float>(pane_w), static_cast<float>(texture_->h)};
    const SDL_FRect dst{static_cast<float>(x), static_cast<float>(top), static_cast<float>(width), static_cast<float>(height)};
    if (!SDL_RenderTexture(canvas.renderer, texture_.get(), &src, &dst)) {
      throw std::runtime_error(std::string("Render HDR waveform: ") + SDL_GetError());
    }
    // A one-row peak in the worker raster can disappear entirely when scaled down.
    // Repaint the full-scan envelope at drawable resolution, preserving isolated peaks.
    const int thickness = std::max(1, canvas.font_size / 10);
    const auto draw_peaks = [&](bool overflow) {
      peaks_.clear();
      const auto& rows = stats.peak_rows;
      const auto edge = [&](int bin) { return static_cast<int>((static_cast<int64_t>(bin) * width + pane_w / 2) / pane_w); };
      for (int i = 0; i < static_cast<int>(rows.size());) {
        const int row = rows[i];
        const int first = i++;
        while (i < static_cast<int>(rows.size()) && rows[i] == row) {
          ++i;
        }
        if (row == kNoPeak || (row == kPeakAboveRange) != overflow) {
          continue;
        }
        const int x0 = std::min(width - 1, edge(first));
        const int y = overflow ? 0 : static_cast<int>((row + 0.5F) * height / texture_->h);
        peaks_.push_back({static_cast<float>(x + x0), static_cast<float>(top + std::max(0, y - thickness / 2)), static_cast<float>(std::max(1, edge(i) - x0)), static_cast<float>(thickness)});
      }
      const auto color = overflow ? kWarning : kGold;
      const float gain = overflow ? 1.0F : options_.intensity;
      if (!peaks_.empty()) {
        SDL_SetRenderDrawColor(canvas.renderer, std::lround(color.r * gain), std::lround(color.g * gain), std::lround(color.b * gain), 255);
        SDL_RenderFillRects(canvas.renderer, peaks_.data(), static_cast<int>(peaks_.size()));
      }
    };
    draw_peaks(false);
    if (over) {
      draw_peaks(true);
    }
    if (!labels) {
      continue;
    }
    TickSpace vertical;
    for (const auto& tick : ticks) {
      const int row = pq_spaced_plot_y(tick.nits, 0, texture_->h, options_.max_nits);
      const int y = top + static_cast<int>((row + 0.5F) * height / texture_->h);
      if (vertical.reserve(y, canvas.font_size, 0)) {
        canvas.text(tick.label, x - pad - canvas.width(tick.label), y, reference_tick(tick.nits) || tick.nits == options_.max_nits ? kText : kMuted);
      }
    }
  }
}
