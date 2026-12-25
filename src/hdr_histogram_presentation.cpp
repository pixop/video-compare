#include "hdr_histogram_presentation.h"
#include "hdr_color.h"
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
  const auto ticks = nits_ticks(options_.max_nits);
  const float pq_max = hdr_color::linear_nits_to_pq_signal(options_.max_nits);
  // Reserve the widest percentage label so changing population never shifts the nit axis.
  const int gutter = canvas.width("18.75%") + 3 * pad;
  const bool labels = canvas.header_h && canvas.height >= canvas.header_h + 10 * pad && canvas.pane_w >= gutter + 6 * canvas.font_size;
  const int left = labels ? gutter : 0;
  const int top = canvas.header_h + (labels ? 2 * pad : 0);
  const int width = canvas.pane_w - left - (labels ? 2 * pad : 0);
  const int height = canvas.height - top - (labels ? 4 * pad : 0);
  const int bottom = top + height - 1;
  const auto plot_y = [&](float pct) {
    return bottom - static_cast<int>(std::lround(percent_fraction(pct, ceiling, options_.logarithmic) * (height - 1)));
  };

  for (int side : {0, 1}) {
    const auto& pane = side ? result_.histogram_data.right : result_.histogram_data.left;
    const auto trc = side ? result_.right_trc : result_.left_trc;
    const bool over = pane.above_range > 0;
    std::string status = options_.logarithmic ? "Pixels (log)" : "Pixels";
    std::string compact = options_.logarithmic ? "Log" : "";
    if (over) {
      const auto percent = percent_of_valid(pane.above_range, pane.valid_total);
      char share[16];
      if (percent < 0.01F) {
        std::snprintf(share, sizeof(share), "%llu px", static_cast<unsigned long long>(pane.above_range));
      } else if (percent > 99.9F && pane.above_range < pane.valid_total) {
        std::snprintf(share, sizeof(share), ">99.9%%");
      } else {
        std::snprintf(share, sizeof(share), "%.3g%%", static_cast<double>(percent));
      }
      compact = "> " + format_nits(options_.max_nits) + " nits";
      status = (options_.logarithmic ? "Log   " : "") + std::string(share) + " " + compact;
    }
    canvas.header(side, hdr_color::native_hdr_transfer_label(trc), "Luminance (nits)", {status, compact, kBlue, over}, "nits");
    const int x0 = side * canvas.pane_w + left;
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
    for (const auto& tick : ticks) {
      const int x = x0 + static_cast<int>(std::lround(hdr_color::linear_nits_to_pq_signal(tick.nits) / pq_max * (width - 1)));
      const bool reference = hdr_luminance_waveform::reference_tick(tick.nits);
      if (options_.graticule) {
        canvas.fill(x, top, 1, height, reference ? kReference : kGrid);
      }
      if (labels) {
        const int tw = canvas.width(tick.label);
        const int start = std::max(x0 - pad, std::min(x - tw / 2, x0 + width - tw));
        if (horizontal.reserve(start, tw, 2 * pad / 3)) {
          canvas.text(tick.label, start, bottom + 2 * pad, reference || tick.nits == options_.max_nits ? kText : kMuted);
        }
      }
    }

    if (!pane.valid_total) {
      canvas.centered(side, "No samples");
      continue;
    }
    // Draw the retained bins directly in drawable pixels, leaving the axes outside the data.
    std::array<SDL_FRect, kBinCount> bars;
    int count = 0;
    const auto edge = [&](int bin) {
      return std::min(width, static_cast<int>(std::lround(bin * width / (pq_max * kBinCount))));
    };
    for (int bin = 0; bin < kBinCount; ++bin) {
      if (!pane.bins[bin]) {
        continue;
      }
      const int x = std::min(width - 1, edge(bin));
      const int y = plot_y(percent_of_valid(pane.bins[bin], pane.valid_total));
      bars[count++] = {static_cast<float>(x0 + x), static_cast<float>(y), static_cast<float>(std::max(1, edge(bin + 1) - x)), static_cast<float>(bottom - y + 1)};
    }
    if (count) {
      SDL_SetRenderDrawColor(canvas.renderer, kBlue.r, kBlue.g, kBlue.b, 255);
      SDL_RenderFillRects(canvas.renderer, bars.data(), count);
    }
    if (over) {
      canvas.fill(x0 + width - 1, top, 1, height, kWarning);
    }
  }
}
