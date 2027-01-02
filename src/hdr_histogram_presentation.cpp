#include "hdr_histogram_presentation.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include "hdr_color.h"
#include "hdr_scope_channels.h"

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

// Split a column at each bar top, coloring each intersection exactly once.
void overlay_bars(OverlayRects& rects, int x, int width, int bottom, const std::array<int, 3>& tops) {
  for (int y = bottom + 1; y > 0;) {
    unsigned mask = 0;
    int next = 0;

    for (int c = 0; c < 3; ++c) {
      if (tops[c] < y) {
        mask |= 1U << c;
        next = std::max(next, tops[c]);
      }
    }

    if (!mask) {
      return;
    }

    rects.add(mask, {static_cast<float>(x), static_cast<float>(next), static_cast<float>(width), static_cast<float>(y - next)});
    y = next;
  }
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
  const auto plots = plot_grid(layout, options_.display_mode);

  const bool stack = plots.rows > 1;
  const bool parade = plots.columns > 1;
  const bool signal = layout.mode == ScopeColorMode::Yuv;

  const bool dual_scale = signal && plots.overlay;
  const auto ticks = nits_ticks(options_.max_nits);
  const float pq_max = signal ? 1.0F : hdr_color::linear_nits_to_pq_signal(options_.max_nits);

  // Reserve the widest percentage label so changing population never shifts the axis.
  const int gutter = canvas.width("18.75%") + 3 * pad + (stack ? 4 * pad : 0);
  const int min_height = (stack ? 18 : (parade || dual_scale) ? 13 : 10) * pad;

  const bool labels = canvas.header_h && canvas.height >= canvas.header_h + min_height && canvas.pane_w >= gutter + (parade ? 15 : 6) * canvas.font_size;

  const int left = labels ? gutter : 0;
  const int start = canvas.header_h + (labels ? (parade ? 4 : 2) * pad : 0);

  const int gap_x = labels ? 2 * pad : 0;
  const int gap_y = labels ? (signal ? 4 : 3) * pad : 0;

  const int width = (canvas.pane_w - left - (labels ? 2 * pad : 0) - (plots.columns - 1) * gap_x) / plots.columns;
  const int height = (canvas.height - start - (labels ? (dual_scale ? 7 : 4) * pad : 0) - (plots.rows - 1) * gap_y) / plots.rows;

  if (width <= 0 || height <= 0) {
    return;
  }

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

    for (int c = 0; c < plots.count(); ++c) {
      const auto& pane = get_pane(c);
      const auto color = channel_color(layout, c);

      const int x0 = side * canvas.pane_w + left + (parade ? c * (width + gap_x) : 0);
      const int top = start + (stack ? c * (height + gap_y) : 0);
      const int bottom = top + height - 1;

      const auto plot_y = [&](float pct) { return bottom - static_cast<int>(std::lround(percent_fraction(pct, ceiling, options_.logarithmic) * (height - 1))); };

      if (labels && stack) {
        canvas.text(channel(layout, c).name, side * canvas.pane_w + 2 * pad, top + height / 2, color);
      } else if (labels && parade) {
        const auto* name = channel(layout, c).name;
        canvas.text(name, x0 + (width - canvas.width(name)) / 2, top - 2 * pad, color);
      } else if (labels && plots.overlay) {
        const int center = side * canvas.pane_w + left / 2;
        canvas.legend(layout, center, bottom + 2 * pad, 0, dual_scale ? 1 : 3);

        if (dual_scale) {
          canvas.legend(layout, center, bottom + 5 * pad, 1, 3);
        }
      }

      TickSpace vertical;

      for (float pct : percentages) {
        const int y = plot_y(pct);

        if (options_.graticule) {
          canvas.fill(x0, y, width, 1, kGrid);
        }

        if (labels && (!parade || c == 0) && vertical.reserve(y, canvas.font_size, 1)) {
          const auto text = format_hdr_histogram_percent_tick(pct);
          canvas.text(text, x0 - pad - canvas.width(text), y);
        }
      }

      TickSpace horizontal;

      const auto draw_tick = [&](float pos, const std::string& label, bool reference, bool endpoint, bool second = false) {
        const int x = x0 + static_cast<int>(std::lround(pos * (width - 1)));

        if (options_.graticule && !second) {
          canvas.fill(x, top, 1, height, reference ? kReference : kGrid);
        }

        if (labels && (signal || !stack || c == count - 1)) {
          const int tw = canvas.width(label);
          const int tx = std::max(x0 - pad, std::min(x - tw / 2, x0 + width - tw));

          if (horizontal.reserve(tx, tw, 2 * pad / 3)) {
            canvas.text(label, tx, bottom + (second ? 5 : 2) * pad, reference || endpoint ? kText : kMuted);
          }
        }
      };

      if (signal) {
        for (int axis = 0; axis < (dual_scale && labels ? 2 : 1); ++axis) {
          horizontal = {};

          for (const auto& tick : signal_ticks(axis || layout.index(c) != 0)) {
            draw_tick(tick.position, tick.label, tick.position == 0.5F, tick.position == 0 || tick.position == 1, axis != 0);
          }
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
      const auto edge = [&](int bin) { return std::min(width, static_cast<int>(std::lround(bin * width / (pq_max * kBinCount)))); };

      if (plots.overlay) {
        // When several bins share a pixel, keep the tallest bar per channel.
        for (int bin = 0; bin < kBinCount;) {
          const int x = std::min(width - 1, edge(bin));
          std::array<int, 3> tops{bottom + 1, bottom + 1, bottom + 1};

          do {
            for (int i = 0; i < 3; ++i) {
              const auto& data = get_pane(i);

              if (data.bins[bin]) {
                tops[i] = std::min(tops[i], plot_y(percent_of_valid(data.bins[bin], data.valid_total)));
              }
            }

            ++bin;
          } while (bin < kBinCount && std::min(width - 1, edge(bin)) == x);

          overlay_bars(overlay_, x0 + x, std::max(1, edge(bin) - x), bottom, tops);
        }

        overlay_.draw(canvas, layout);

        if (over) {
          canvas.fill(x0 + width - 1, top, 1, height, kWarning);
        }
        continue;
      }

      std::array<SDL_FRect, kBinCount> bars;
      int bar_count = 0;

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
