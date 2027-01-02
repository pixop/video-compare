#include "hdr_vectorscope_presentation.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include "hdr_vectorscope.h"

namespace {
using namespace hdr_scope;
using namespace hdr_vectorscope;

struct Plot {
  int cx, cy, radius;
  int zoom;

  int x(float cb) const { return cx + static_cast<int>(std::lround(2 * radius * zoom * cb)); }

  int y(float cr) const { return cy - static_cast<int>(std::lround(2 * radius * zoom * cr)); }
};

void rings(Canvas& canvas, const Plot& plot) {
  // Radii mark quarters of the visible axis range. Keep a single circular scale in both panes.
  constexpr int segments = 256;

  static const auto circle = [] {
    std::array<SDL_FPoint, segments + 1> points{};

    for (int i = 0; i <= segments; ++i) {
      const float theta = 6.28318530718F * i / segments;
      points[i] = {std::cos(theta), std::sin(theta)};
    }

    return points;
  }();

  std::array<SDL_FPoint, segments + 1> points{};

  for (int ring = 1; ring <= 4; ++ring) {
    const float radius = plot.radius * (ring / 4.0F);

    for (int i = 0; i <= segments; ++i) {
      points[i] = {plot.cx + radius * circle[i].x, plot.cy + radius * circle[i].y};
    }

    const Uint8 shade = ring == 4 ? 65 : 36;
    SDL_SetRenderDrawColor(canvas.renderer, shade, shade, shade, 255);
    SDL_RenderLines(canvas.renderer, points.data(), static_cast<int>(points.size()));
  }

  constexpr SDL_Color axis{80, 80, 80, 255};
  canvas.fill(plot.cx - plot.radius, plot.cy, 2 * plot.radius + 1, 1, axis);
  canvas.fill(plot.cx, plot.cy - plot.radius, 1, 2 * plot.radius + 1, axis);

  const int tick = std::max(1, canvas.pad / 2);

  for (int i = -3; i <= 3; ++i) {
    if (i) {
      canvas.fill(plot.cx + i * plot.radius / 4, plot.cy - tick, 1, 2 * tick + 1, kMuted);
      canvas.fill(plot.cx - tick, plot.cy + i * plot.radius / 4, 2 * tick + 1, 1, kMuted);
    }
  }
}

void rgb_grid(Canvas& canvas, const Plot& plot) {
  const int left = plot.cx - plot.radius;
  const int top = plot.cy - plot.radius;

  for (int i = 0; i <= 4; ++i) {
    const int d = i * plot.radius / 2;
    const auto color = i % 2 == 0 ? kReference : kGrid;

    canvas.fill(left + d, top, 1, 2 * plot.radius + 1, color);
    canvas.fill(left, top + d, 2 * plot.radius + 1, 1, color);
  }

  SDL_SetRenderDrawColor(canvas.renderer, 80, 80, 80, 255);
  SDL_RenderLine(canvas.renderer, left, plot.cy + plot.radius, plot.cx + plot.radius, top);
}

void graticule(Canvas& canvas, const Plot& plot, const PaneVectorscope& pane, const VectorscopeOptions& options, bool rgb) {
  if (options.graticule == Graticule::None || plot.radius < 4) {
    return;
  }

  const bool labels = options.labels && plot.radius >= 5 * canvas.font_size;

  if (labels) {
    canvas.text(rgb ? "R′" : "+Cr", plot.cx + canvas.pad, plot.cy - plot.radius + canvas.pad * 2, kMuted);
    const auto* horizontal = rgb ? "B′" : "+Cb";

    canvas.text(horizontal, plot.cx + plot.radius - canvas.width(horizontal) - canvas.pad, plot.cy - 2 * canvas.pad, kMuted);
  }

  if (!options.targets || pane.status != PaneStatus::Ok) {
    return;
  }

  const auto& bars = pane.plot_transfer == PanePlotTransfer::NativeHlg ? bt2111_chromatic_bar_targets_hlg() : bt2111_chromatic_bar_targets_pq();

  constexpr std::array<SDL_Color, 6> colors{{
      {255, 108, 108, 255},
      {100, 228, 131, 255},
      {114, 152, 255, 255},
      {86, 220, 227, 255},
      {238, 122, 224, 255},
      {245, 214, 96, 255},
  }};

  const int half = std::max(2, std::min(canvas.pad, plot.radius / 16));
  const int line = std::max(1, canvas.font_size / 14);

  for (size_t i = 0; i < bars.size(); ++i) {
    const auto& bar = bars[i];

    // On B′/R′ axes, red coincides with yellow and blue with cyan.
    if (rgb && (i == 3 || i == 5)) {
      continue;
    }

    const int x = plot.x(rgb ? bar.b / 65535.0F - 0.5F : bar.cb);
    const int y = plot.y(rgb ? bar.r / 65535.0F - 0.5F : bar.cr);

    if (std::abs(x - plot.cx) > plot.radius || std::abs(y - plot.cy) > plot.radius) {
      continue;
    }

    const auto color = options.graticule == Graticule::Color ? colors[i] : kText;

    // Leave the center open so hitting a target never hides the measured trace.
    for (int sign : {-1, 1}) {
      canvas.fill(x - half, y + sign * half, 2 * half + line, line, color);
      canvas.fill(x + sign * half, y - half, line, 2 * half + line, color);
    }

    if (labels) {
      const char* text = rgb && i == 0 ? "R/Y" : rgb && i == 2 ? "B/C" : bar.name;
      const int tw = canvas.width(text);

      const int right = x + half + canvas.pad;
      const int left = x - half - canvas.pad - tw;

      const int tx = rgb ? (right + tw <= plot.cx + plot.radius ? right : left) : (x > plot.cx ? right : left);
      const int ty = rgb ? std::max(plot.cy - plot.radius + canvas.pad, std::min(y, plot.cy + plot.radius - canvas.pad)) : y;

      canvas.text(text, tx, ty, color);
    }
  }
}

// Each occupied bin covers its own cell on the zoomed grid. Draw the brightest
// densities last so small panes preserve peaks when several bins share a pixel.
using Traces = std::array<std::vector<SDL_FRect>, 221>;

bool collect_density(const PaneVectorscope& pane, const Plot& plot, int pad, double log_peak, Traces& traces) {
  if (pane.status != PaneStatus::Ok || !pane.valid_total || log_peak <= 0.0) {
    return false;
  }

  const int extent = kNeutralBin / plot.zoom;
  const double scale = (traces.size() - 1) / log_peak;

  // Most occupied bins contain only a few samples. Avoid a transcendental call
  // per bin on the presentation thread while preserving the same log scale.
  static const auto logs = [] {
    std::array<double, 1024> table{};

    for (size_t i = 0; i < table.size(); ++i) {
      table[i] = std::log1p(static_cast<double>(i));
    }

    return table;
  }();

  const double step = static_cast<double>(plot.radius) / extent;

  // Project once per axis. The square grid uses the same edges on both axes.
  struct Span {
    int first, size;
  };

  std::array<Span, kGridSize> spans;
  std::array<Span, kGridSize> dots;

  const int dot = plot.radius >= 12 * pad ? std::max(1, pad / 3) : 0;

  for (int bin = -extent; bin <= extent; ++bin) {
    const int center = static_cast<int>(std::lround(bin * step));
    const int lo = step <= 1 ? center : std::max(-plot.radius, static_cast<int>(std::ceil((bin - 0.5) * step)));
    const int hi = step <= 1 ? center + 1 : std::min(plot.radius + 1, static_cast<int>(std::ceil((bin + 0.5) * step)));

    spans[bin + extent] = {lo, hi - lo};

    // Keep concentrated signals such as a grayscale ramp visible at display scale.
    const int a = std::max(-plot.radius, std::min(lo, center - dot));
    const int b = std::min(plot.radius + 1, std::max(hi, center + dot + 1));

    dots[bin + extent] = {a, b - a};
  }

  uint64_t visible = 0;

  for (int cr = -extent; cr <= extent; ++cr) {
    const auto* row = pane.bins.data() + cb_cr_bins_to_flat_index(kNeutralBin, kNeutralBin + cr);

    for (int cb = -extent; cb <= extent; ++cb) {
      const auto count = row[cb];
      if (!count) {
        continue;
      }

      visible += count;

      const double weight = count < logs.size() ? logs[count] : std::log1p(static_cast<double>(count));
      const size_t density = static_cast<size_t>(weight * scale + 0.5);
      const auto& cells = count > pane.valid_total / 100 ? dots : spans;
      const auto& x = cells[extent + cb];
      const auto& y = cells[extent - cr];

      traces[density].push_back({static_cast<float>(plot.cx + x.first), static_cast<float>(plot.cy + y.first), static_cast<float>(x.size), static_cast<float>(y.size)});
    }
  }

  return visible < pane.valid_total;
}

void header(Canvas& canvas, int side, const PaneVectorscope& pane, const VectorscopeOptions& options, bool outside, bool rgb) {
  if (pane.status == PaneStatus::Unavailable) {
    canvas.header(side, "Unavailable", "", {"", "", kMuted});
    return;
  }

  const bool hlg = pane.plot_transfer == PanePlotTransfer::NativeHlg;
  const char* transfer = hlg ? "HLG" : pane.plot_transfer == PanePlotTransfer::SdrDerivedPq ? "SDR → PQ" : "PQ";
  const bool bars = options.targets && options.graticule != Graticule::None && options.zoom == 1;
  const std::string axes = rgb ? "B′/R′" : "Cb/Cr";

  const std::string detail = bars ? std::string(rgb ? "B′/R′  " : "") + (hlg ? "75% bars" : "58% bars") : axes;
  const char* range = options.zoom == 1 ? "±0.5" : options.zoom == 2 ? "2×  ±0.25" : "4×  ±0.125";

  if (rgb) {
    range = options.zoom == 1 ? "0–1" : options.zoom == 2 ? "2×  0.25–0.75" : "4×  0.375–0.625";
  }

  std::string compact = std::to_string(options.zoom) + "×";

  if (outside) {
    compact += "  Off scale";
  }

  canvas.header(side, transfer, detail, {outside ? std::string(range) + "  Off scale" : range, compact, kMuted, outside}, rgb ? axes : "");
}
}  // namespace

void HdrVectorscopePresentation::draw(Canvas& canvas) {
  const auto& data = *result_.vectorscope_data;
  const int height = canvas.height - canvas.header_h;

  const int radius = std::max(0, (std::min(canvas.pane_w, height) - 1) / 2 - canvas.pad);

  for (auto& level : traces_) {
    level.clear();
  }

  const double peak = std::log1p(static_cast<double>(shared_density_scale_max(data)));

  const auto plot_for = [&](int side) { return Plot{side * canvas.pane_w + canvas.pane_w / 2, canvas.header_h + height / 2, radius, options_.zoom}; };

  for (int side : {0, 1}) {
    const auto& pane = side ? data.right : data.left;
    const auto plot = plot_for(side);

    const bool outside = collect_density(pane, plot, canvas.pad, peak, traces_);
    header(canvas, side, pane, options_, outside, data.rgb_axes);

    if (pane.status == PaneStatus::Unavailable || !pane.valid_total) {
      canvas.centered(side, pane.status == PaneStatus::Unavailable ? "Unsupported metadata" : "No samples");
    } else if (options_.graticule != Graticule::None && radius >= 4) {
      if (data.rgb_axes) {
        rgb_grid(canvas, plot);
      } else {
        rings(canvas, plot);
      }
    }
  }

  if (options_.intensity > 0) {
    for (int v = 0; v < static_cast<int>(traces_.size()); ++v) {
      const auto& rects = traces_[v];

      if (rects.empty()) {
        continue;
      }

      const auto green = static_cast<Uint8>(std::lround(std::min(255, v + 40) * options_.intensity));
      const auto blue = static_cast<Uint8>(std::lround(std::min(255, v + 80) * options_.intensity));

      SDL_SetRenderDrawColor(canvas.renderer, 0, green, blue, 255);

      if (!SDL_RenderFillRects(canvas.renderer, rects.data(), static_cast<int>(rects.size()))) {
        throw std::runtime_error(std::string("Render HDR vectorscope: ") + SDL_GetError());
      }
    }
  }

  // Dense signals may cover the entire plot. Keep targets and axis names legible.
  for (int side : {0, 1}) {
    const auto& pane = side ? data.right : data.left;

    if (pane.status == PaneStatus::Ok && pane.valid_total) {
      graticule(canvas, plot_for(side), pane, options_, data.rgb_axes);
    }
  }
}
