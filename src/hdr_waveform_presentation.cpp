#include "hdr_waveform_presentation.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include "hdr_color.h"
#include "hdr_luminance_waveform.h"
#include "hdr_scope_channels.h"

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
  const auto plots = plot_grid(layout, options_.display);

  const bool stack = plots.rows > 1;
  const bool parade = plots.columns > 1;
  const bool dual_scale = signal && plots.overlay;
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

  // Put the signed chroma ruler on the right of a Y′CbCr overlay.
  const int rulers = dual_scale ? 2 : signal ? plots.columns : 1;

  if (stack) {
    gutter += 4 * pad;
  }

  const bool labels = canvas.header_h && canvas.height >= canvas.header_h + (stack ? 18 : 8) * pad && canvas.pane_w >= rulers * gutter + plots.columns * 3 * canvas.font_size;

  const int left = labels ? gutter : 0;
  const int start = canvas.header_h + (labels ? 2 * pad : 0);

  const int gap_x = parade && canvas.pane_w >= 6 * pad ? pad : 0;
  const int gap_y = stack && labels ? 3 * pad : 0;

  const int width = (canvas.pane_w - rulers * left - (labels && !dual_scale ? 2 * pad : 0) - (plots.columns - 1) * gap_x) / plots.columns;
  const int height = (canvas.height - start - (labels ? (parade || plots.overlay ? 4 : 2) * pad : 0) - (plots.rows - 1) * gap_y) / plots.rows;
  const int columns = texture_->w / (2 * plots.columns);
  const int rows = texture_->h / plots.rows;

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

    for (int c = 0; c < plots.count(); ++c) {
      const int col = c % plots.columns;
      const int row = c / plots.columns;

      const int x = side * canvas.pane_w + left + col * (width + gap_x + (signal ? left : 0));
      const int top = start + row * (height + gap_y);
      const SDL_FRect src{static_cast<float>((side * plots.columns + col) * columns), static_cast<float>(row * rows), static_cast<float>(columns), static_cast<float>(rows)};
      const SDL_FRect dst{static_cast<float>(x), static_cast<float>(top), static_cast<float>(width), static_cast<float>(height)};

      if (!SDL_RenderTexture(canvas.renderer, texture_.get(), &src, &dst)) {
        throw std::runtime_error(std::string("Render HDR waveform: ") + SDL_GetError());
      }

      draw_peaks(canvas, stats, c, src, dst, plots.overlay);

      if (!labels) {
        continue;
      }

      if (stack) {
        canvas.text(channel(layout, c).name, side * canvas.pane_w + 2 * pad, top + height / 2, channel_color(layout, c));
      } else if (parade) {
        const auto* name = channel(layout, c).name;
        canvas.text(name, x + (width - canvas.width(name)) / 2, top + height + 2 * pad, channel_color(layout, c));
      } else if (dual_scale) {
        canvas.legend(layout, x - left / 2, top + height + 2 * pad, 0, 1);
        canvas.legend(layout, x + width + left / 2, top + height + 2 * pad, 1, 3);
      } else if (plots.overlay) {
        canvas.legend(layout, x + width / 2, top + height + 2 * pad);
      }

      TickSpace vertical;

      const auto label = [&](int tick_row, const std::string& text, bool reference, bool right = false) {
        const int y = top + static_cast<int>((tick_row + 0.5F) * height / rows);

        if (vertical.reserve(y, canvas.font_size, 0)) {
          canvas.text(text, right ? x + width + pad : x - pad - canvas.width(text), y, reference ? kText : kMuted);
        }
      };

      if (signal) {
        for (int axis = 0; axis < (dual_scale ? 2 : 1); ++axis) {
          vertical = {};

          for (const auto& tick : signal_ticks(axis || layout.index(c) != 0)) {
            label(std::lround((1 - tick.position) * (rows - 1)), tick.label, tick.position == 0.5F, axis != 0);
          }
        }
      } else if (col == 0) {
        for (const auto& tick : ticks) {
          label(pq_spaced_plot_y(tick.nits, 0, rows, options_.max_nits), tick.label, reference_tick(tick.nits) || tick.nits == options_.max_nits);
        }
      }
    }
  }
}

// Repaint the full-scan envelope at drawable resolution so isolated peaks
// survive when the worker raster is scaled down.
void HdrWaveformPresentation::draw_peaks(Canvas& canvas, const PaneStats& stats, int plot, const SDL_FRect& src, const SDL_FRect& dst, bool overlay) {
  const auto& layout = result_.channels;
  const int columns = static_cast<int>(src.w);
  const auto& rows = stats.peak_rows;
  const int offset = plot * columns;
  const int width = static_cast<int>(dst.w);

  const auto edge = [&](int bin) { return static_cast<int>((static_cast<int64_t>(bin) * width + columns / 2) / columns); };

  const int thickness = std::max(1, canvas.font_size / 10);

  const auto rect = [&](int first, int end, int row) {
    const int x = std::min(width - 1, edge(first));
    const int y = row == kPeakAboveRange ? 0 : static_cast<int>((row + 0.5F) * dst.h / src.h);

    const bool warning = row == kPeakAboveRange && layout.mode == ScopeColorMode::Rgb;

    return SDL_FRect{dst.x + x, dst.y + std::max(0, y - thickness / 2), static_cast<float>(std::max(1, edge(end) - x)), static_cast<float>(warning ? 2 * thickness : thickness)};
  };

  if (overlay) {
    if (static_cast<int>(rows.size()) < 3 * columns) {
      return;
    }

    // Keep each channel's highest peak per display column after a resize,
    // then merge peaks that land on the same display row.
    // Paint over-range warnings last so no channel can obscure them.
    peaks_.clear();

    for (int i = 0; i < columns;) {
      const int first = i++;
      const int x = std::min(width - 1, edge(first));

      while (i < columns && std::min(width - 1, edge(i)) == x) {
        ++i;
      }

      std::array<SDL_FRect, 3> points{};
      std::array<unsigned, 3> masks{};
      int used = 0;
      bool clipped = false;

      for (int c = 0; c < 3; ++c) {
        int row = kNoPeak;

        for (int col = first; col < i; ++col) {
          const int sample = rows[c * columns + col];

          if (sample == kPeakAboveRange) {
            clipped = true;
          } else if (sample >= 0 && (row == kNoPeak || sample < row)) {
            row = sample;
          }
        }

        if (row == kNoPeak) {
          continue;
        }

        const auto point = rect(first, i, row);
        int j = 0;

        while (j < used && points[j].y != point.y) {
          ++j;
        }

        if (j == used) {
          points[used++] = point;
        }

        masks[j] |= 1U << c;
      }

      for (int j = 0; j < used; ++j) {
        overlay_.add(masks[j], points[j]);
      }

      if (clipped) {
        peaks_.push_back(rect(first, i, kPeakAboveRange));
      }
    }

    overlay_.draw(canvas, layout, options_.intensity);

    if (!peaks_.empty()) {
      SDL_SetRenderDrawColor(canvas.renderer, kWarning.r, kWarning.g, kWarning.b, 255);
      SDL_RenderFillRects(canvas.renderer, peaks_.data(), static_cast<int>(peaks_.size()));
    }

    return;
  }

  const auto trace = layout.mode == ScopeColorMode::Luminance ? kGold : channel_color(layout, plot);
  const int end = std::min(columns, static_cast<int>(rows.size()) - offset);

  const auto draw = [&](bool overflow) {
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

      peaks_.push_back(rect(first, i, row));
    }

    const auto color = overflow ? kWarning : trace;
    const float gain = overflow ? 1.0F : options_.intensity;

    if (!peaks_.empty()) {
      SDL_SetRenderDrawColor(canvas.renderer, std::lround(color.r * gain), std::lround(color.g * gain), std::lround(color.b * gain), 255);
      SDL_RenderFillRects(canvas.renderer, peaks_.data(), static_cast<int>(peaks_.size()));
    }
  };

  draw(false);

  if (stats.peak_nits > options_.max_nits) {
    draw(true);
  }
}
