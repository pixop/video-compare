#include "hdr_histogram_presentation.h"
#include "hdr_color.h"
#include "hdr_scope_channels.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace {
using namespace hdr_luminance_histogram;
using namespace hdr_scope;

// A soft floor at one pixel per million keeps zero defined and sparse highlights visible.
float percent_fraction(float percent, float ceiling, bool logarithmic) {
  constexpr float floor = 0.0001F;
  return logarithmic ? std::log1p(percent / floor) / std::log1p(ceiling / floor) : percent / ceiling;
}

std::vector<float> percent_ticks(float ceiling, bool logarithmic) {
  if (!logarithmic) {
    return {0, ceiling, ceiling / 2, ceiling / 4, ceiling * 0.75F};
  }
  std::vector<float> ticks{0, ceiling};
  for (float value : {0.001F, 0.01F, 0.1F, 1.0F, 10.0F}) {
    if (value < ceiling) {
      ticks.push_back(value);
    }
  }
  return ticks;
}
}  // namespace

std::string format_hdr_histogram_percent_tick(float percent) {
  char text[16];
  std::snprintf(text, sizeof(text), "%g%%", static_cast<double>(percent));
  return text;
}

void HdrHistogramPresentation::draw(Canvas& canvas) {
  const int pad = canvas.pad;
  const float ceiling = result_.percent_axis_ceiling;
  const auto percentages = percent_ticks(ceiling, options_.logarithmic);
  const auto& layout = result_.channels;
  const int count = layout.count();
  const bool signal = layout.mode == ScopeColorMode::Yuv;
  const auto ticks = nits_ticks(options_.max_nits);
  const float pq_max = signal ? 1.0F : hdr_color::linear_nits_to_pq_signal(options_.max_nits);
  // Reserve the widest percentage label so changing population never shifts the axis.
  const int gutter = canvas.width("18.75%") + 3 * pad + (count > 1 ? 4 * pad : 0);
  const bool labels = canvas.header_h && canvas.height >= canvas.header_h + (count > 1 ? 18 : 10) * pad && canvas.pane_w >= gutter + 6 * canvas.font_size;
  const int left = labels ? gutter : 0;
  const int start = canvas.header_h + (labels ? 2 * pad : 0);
  const int width = canvas.pane_w - left - (labels ? 2 * pad : 0);
  const int gap = labels ? (signal ? 4 : 3) * pad : 0;
  const int height = std::max(1, (canvas.height - start - (labels ? 4 * pad : 0) - (count - 1) * gap) / count);

  for (int side : {0, 1}) {
    const auto get_pane = [&](int plot) -> const PaneHistogram& {
      const auto& data = result_.histograms[plot];
      return side ? data.right : data.left;
    };
    const auto trc = side ? result_.right_trc : result_.left_trc;
    std::string clipped;
    for (int c = 0; c < count; ++c) {
      if (get_pane(c).above_range && layout.mode == ScopeColorMode::Rgb) {
        clipped += channel(layout, c).name;
      }
    }
    const auto& first = get_pane(0);
    const bool over = first.above_range || !clipped.empty();
    std::string status = options_.logarithmic ? "Pixels (log)" : "Pixels";
    std::string compact = options_.logarithmic ? "Log" : "";
    if (over) {
      compact = "> " + format_nits(options_.max_nits) + " nits";
      if (count == 1) {
        const auto percent = percent_of_valid(first.above_range, first.valid_total);
        char share[16];
        if (percent < 0.01F) {
          std::snprintf(share, sizeof(share), "%llu px", static_cast<unsigned long long>(first.above_range));
        } else if (percent > 99.9F && first.above_range < first.valid_total) {
          std::snprintf(share, sizeof(share), ">99.9%%");
        } else {
          std::snprintf(share, sizeof(share), "%.3g%%", static_cast<double>(percent));
        }
        clipped = share;
      }
      status = (options_.logarithmic ? "Log   " : "") + clipped + " " + compact;
    }
    canvas.header(side, transfer_label(trc, layout.mode), channel_label(layout), {status, compact, kBlue, over}, channel_label(layout, true));
    const int x0 = side * canvas.pane_w + left;
    for (int c = 0; c < count; ++c) {
      const auto& pane = get_pane(c);
      const auto color = channel_color(layout, c);
      const int top = start + c * (height + gap);
      const int bottom = top + height - 1;
      const auto plot_y = [&](float pct) {
        return bottom - static_cast<int>(std::lround(percent_fraction(pct, ceiling, options_.logarithmic) * (height - 1)));
      };
      if (labels && count > 1) {
        canvas.text(channel(layout, c).name, side * canvas.pane_w + 2 * pad, top + height / 2, color);
      }
      TickSpace vertical;
      for (float pct : percentages) {
        const int y = plot_y(pct);
        if (options_.graticule) {
          canvas.fill(x0, y, width, 1, kGrid);
        }
        if (labels && vertical.reserve(y, canvas.font_size, 1)) {
          const auto text = format_hdr_histogram_percent_tick(pct);
          canvas.text(text, x0 - pad - canvas.width(text), y);
        }
      }

      TickSpace horizontal;
      const auto draw_tick = [&](float pos, const std::string& label, bool reference, bool endpoint) {
        const int x = x0 + static_cast<int>(std::lround(pos * (width - 1)));
        if (options_.graticule) {
          canvas.fill(x, top, 1, height, reference ? kReference : kGrid);
        }
        if (labels && (signal || c == count - 1)) {
          const int tw = canvas.width(label);
          const int tx = std::max(x0 - pad, std::min(x - tw / 2, x0 + width - tw));
          if (horizontal.reserve(tx, tw, 2 * pad / 3)) {
            canvas.text(label, tx, bottom + 2 * pad, reference || endpoint ? kText : kMuted);
          }
        }
      };
      if (signal) {
        for (const auto& tick : signal_ticks(layout.index(c) != 0)) {
          draw_tick(tick.position, tick.label, tick.position == 0.5F, tick.position == 0 || tick.position == 1);
        }
      } else {
        for (const auto& tick : ticks) {
          draw_tick(hdr_color::linear_nits_to_pq_signal(tick.nits) / pq_max, tick.label, hdr_luminance_waveform::reference_tick(tick.nits), tick.nits == options_.max_nits);
        }
      }

      if (!pane.valid_total) {
        continue;
      }
      // Draw the retained bins directly in drawable pixels, leaving the axes outside the data.
      std::array<SDL_FRect, kBinCount> bars;
      int bar_count = 0;
      const auto edge = [&](int bin) {
        return std::min(width, static_cast<int>(std::lround(bin * width / (pq_max * kBinCount))));
      };
      for (int bin = 0; bin < kBinCount; ++bin) {
        if (!pane.bins[bin]) {
          continue;
        }
        const int x = std::min(width - 1, edge(bin));
        const int y = plot_y(percent_of_valid(pane.bins[bin], pane.valid_total));
        bars[bar_count++] = {static_cast<float>(x0 + x), static_cast<float>(y), static_cast<float>(std::max(1, edge(bin + 1) - x)), static_cast<float>(bottom - y + 1)};
      }
      if (bar_count) {
        SDL_SetRenderDrawColor(canvas.renderer, color.r, color.g, color.b, 255);
        SDL_RenderFillRects(canvas.renderer, bars.data(), bar_count);
      }
      if (pane.above_range) {
        canvas.fill(x0 + width - 1, top, 1, height, kWarning);
      }
    }
    if (!first.valid_total) {
      canvas.centered(side, "No samples");
    }
  }
}
