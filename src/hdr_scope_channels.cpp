#include "hdr_scope_channels.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include "hdr_luminance_scope_row.h"
#include "hdr_metadata.h"
#include "row_workers.h"

namespace hdr_scope_job {

Channel overlay_color(const ChannelLayout& layout, unsigned mask) {
  const bool rgb = layout.mode == ScopeColorMode::Rgb;

  switch (mask) {
    case 1:
      return channel(layout, 0);
    case 2:
      return channel(layout, 1);
    case 4:
      return channel(layout, 2);
    case 3:
      return rgb ? Channel{"RG", 255, 224, 97} : Channel{"Y′Cb", 183, 241, 255};
    case 5:
      return rgb ? Channel{"RB", 241, 132, 255} : Channel{"Y′Cr", 255, 208, 235};
    case 6:
      return rgb ? Channel{"GB", 85, 231, 238} : Channel{"CbCr", 191, 131, 255};
    case 7:
      return {"", 255, 255, 255};
    default:
      return {"", 0, 0, 0};
  }
}

namespace {
using namespace hdr_luminance_histogram;
using namespace hdr_luminance_waveform;

// BT.2100 non-constant-luminance signals. Bias both signed chroma axes by
// half a unit for indexing. Integer numerators keep neutral exactly centered.
std::array<double, 3> yuv(const uint16_t* p) {
  const int y = 2627 * p[0] + 6780 * p[1] + 593 * p[2];

  return {y / (10000.0 * 65535), (9407 * 65535 + 10000 * p[2] - y) / (18814.0 * 65535), (7373 * 65535 + 10000 * p[0] - y) / (14746.0 * 65535)};
}

// PQ is channel independent. Cache the exact same bin and row decisions
// used by the luminance plots for each decoded code, once per submitter.
struct PqGrid {
  std::vector<uint8_t> bins;
  std::vector<int> rows;
  int height{0};
  int max_nits{0};

  void prepare(const float* lut, bool histogram, int h, int limit) {
    if (histogram && bins.empty()) {
      bins.resize(65536);

      for (size_t i = 0; i < bins.size(); ++i) {
        bins[i] = static_cast<uint8_t>(bin_index_for_display_nits(lut[i]));
      }
    }

    if (h > 0 && (h != height || max_nits != limit)) {
      rows.resize(65536);

      for (size_t i = 0; i < rows.size(); ++i) {
        rows[i] = pq_spaced_plot_row_lookup(lut[i], 0, h, limit);
      }

      height = h;
      max_nits = limit;
    }
  }
};

template <bool rgb, typename Visit>
void visit_row(const AVFrame& frame, const float* lut, hdr_color::ReferenceLevels levels, int row, int first, int end, const Visit& visit) {
  const auto* p = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(row) * frame.linesize[0]) + 3 * first;

  if (!lut) {
    // Match playback for SDR primaries, and F2's derived PQ signal for Y′CbCr.
    for (int x = first; x < end; ++x, p += 3) {
      auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(p[0], p[1], p[2], frame.color_trc, levels, frame.color_primaries);

      if (rgb) {
        // P3 red can put blue below zero in BT.2020. Plot it at the floor,
        // keeping negative peak values reserved for columns without samples.
        for (auto& channel : nits) {
          channel = std::max(0.0F, channel);
        }

        visit(x, nits, nullptr);
      } else {
        visit(x, yuv(hdr_color::linear_bt2020_nits_to_pq_rgb48(nits).data()), nullptr);
      }
    }
  } else if (!rgb) {
    for (int x = first; x < end; ++x, p += 3) {
      visit(x, yuv(p), nullptr);
    }
  } else if (frame.color_trc == AVCOL_TRC_ARIB_STD_B67) {
    // All three channels share the OOTF gain computed from this pixel's scene Y.
    for (int x = first; x < end; ++x, p += 3) {
      visit(x, levels.hlg.rgb_nits(lut[p[0]], lut[p[1]], lut[p[2]]), nullptr);
    }
  } else {
    for (int x = first; x < end; ++x, p += 3) {
      visit(x, std::array<float, 3>{{lut[p[0]], lut[p[1]], lut[p[2]]}}, p);
    }
  }
}

int signal_row(double value, int height) {
  return static_cast<int>(std::lround((1.0 - std::max(0.0, std::min(value, 1.0))) * (height - 1)));
}

void draw_grid(NativeHdrWaveformResult& wave, int max_nits, int height) {
  const auto line = [&](int row, int shade) {
    for (int y = row; y < wave.height; y += height) {
      std::memset(wave.rgb.data() + static_cast<size_t>(y) * wave.width * 3, shade, wave.width * 3);
    }
  };

  if (wave.channels.mode == ScopeColorMode::Rgb) {
    line(0, 60);

    for (const auto& tick : kAxisTicks) {
      if (tick.nits < max_nits) {
        line(pq_spaced_plot_y(tick.nits, 0, height, max_nits), reference_tick(tick.nits) ? 64 : 38);
      }
    }
  } else {
    for (int i = 0; i <= 4; ++i) {
      line(signal_row(i / 4.0, height), i == 2 ? 80 : 38);
    }
  }
}

// A sample can hit the same location many times. Accumulate presence, then
// color each occupied cell once. Unoccupied cells retain the graticule.
void color_traces(NativeHdrWaveformResult& wave, int side, const std::vector<uint8_t>& masks, float gain) {
  std::array<Channel, 8> colors{};

  for (unsigned i = 1; i < colors.size(); ++i) {
    const auto color = overlay_color(wave.channels, i);
    colors[i] = {color.name, static_cast<uint8_t>(color.r * gain), static_cast<uint8_t>(color.g * gain), static_cast<uint8_t>(color.b * gain)};
  }

  const int width = wave.width / 2;

  for (int y = 0; y < wave.height; ++y) {
    auto* dst = wave.rgb.data() + (static_cast<size_t>(y) * wave.width + side * width) * 3;

    for (int x = 0; x < width; ++x) {
      const auto mask = masks[static_cast<size_t>(x) * wave.height + y];

      if (mask) {
        const auto color = colors[mask];
        dst[3 * x] = color.r;
        dst[3 * x + 1] = color.g;
        dst[3 * x + 2] = color.b;
      }
    }
  }
}

using Counts = std::array<PaneHistogram, 3>;

template <bool rgb>
void scan_pane(const NativeHdrWaveformJob& job, int side, NativeHdrHistogramResult* hist, NativeHdrWaveformResult* wave) {
  const AVFrame& frame = *(side ? job.right.frame : job.left.frame);
  const auto levels = side ? job.levels.right : job.levels.left;
  const auto horizon = shared_waveform_horizon(frame.width, frame.height, job.roi_x, job.roi_y, job.roi_w, job.roi_h);

  const auto bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, job.fit, frame.width, frame.height, side ? job.right_content_w : job.left_content_w, side ? job.right_content_h : job.left_content_h);

  if (!bounds.valid || frame.format != AV_PIX_FMT_RGB48LE || !frame.data[0] || frame.linesize[0] < frame.width * 6 || !hdr_metadata::is_native_comparison_transfer(frame.color_trc)) {
    return;
  }

  const int rows = bounds.y1 - bounds.y0;
  const int width = bounds.x1 - bounds.x0;
  const auto* lut = hdr_color::hdr_rgb48_linearization_lut(frame.color_trc);
  const int bands = wave ? wave->channels.count() : 0;
  const auto plots = wave ? plot_grid(wave->channels, job.options.waveform.display) : PlotGrid{1, 1, false};

  const int columns = wave ? wave->width / (2 * plots.columns) : width;
  const int height = wave ? wave->height / plots.rows : 0;

  // Store each column contiguously so workers writing adjacent columns
  // rarely share a cache line. Overlaid channels share the same mask.
  const size_t pitch = wave ? wave->height : 0;
  const size_t channel_step = plots.overlay ? 0 : plots.rows > 1 ? height : columns * pitch;
  const int stride = (rows + kMaxDistributionRows - 1) / kMaxDistributionRows;
  const int limit = job.options.waveform.max_nits;

  thread_local PqGrid grid;

  if (rgb && frame.color_trc == AVCOL_TRC_SMPTE2084) {
    grid.prepare(lut, hist != nullptr, job.options.waveform.intensity > 0 ? height : 0, limit);
  }

  // Capture the submitter's table by reference, including on pool threads.
  const auto& pq_grid = grid;
  std::vector<int> column;
  std::vector<double> peaks;
  std::vector<uint8_t> masks;

  const float gain = 0.78F * job.options.waveform.intensity;

  if (wave) {
    column.resize(width);

    for (int i = 0; i < width; ++i) {
      column[i] = canvas_x_to_plot_column(bounds.x0 + i, horizon, columns);
    }

    peaks.assign(columns * bands, -1.0F);

    if (gain > 0) {
      masks.resize(pitch * (wave->width / 2));
    }
  }

  // Split at plot column boundaries. Each worker owns its trace and peaks,
  // so only the small private histogram arrays need merging.
  auto* pool = workers_for_scope_scan(rows, width);
  std::vector<Counts> partials(hist ? (pool ? pool->size() : 1) : 0);

  const auto boundary = [&](int col) {
    if (!wave) {
      return bounds.x0 + col;
    }

    return bounds.x0 + static_cast<int>(std::lower_bound(column.begin(), column.end(), col) - column.begin());
  };

  const auto scan = [&](int start, int stop, int worker) {
    const int first = boundary(start);
    const int end = boundary(stop);

    for (int y = bounds.y0; y < bounds.y1; ++y) {
      const bool trace = !masks.empty() && (y - bounds.y0) % stride == 0;

      visit_row<rgb>(frame, lut, levels, y, first, end, [&](int x, const auto& values, const uint16_t* pq) {
        if (hist) {
          for (int c = 0; c < hist->channels.count(); ++c) {
            auto& pane = partials[worker][c];
            const int index = hist->channels.index(c);

            const auto v = values[index];

            if (rgb && v > job.options.histogram.max_nits) {
              ++pane.above_range;
            } else {
              const int bin = pq ? pq_grid.bins[pq[index]] : rgb ? bin_index_for_display_nits(v) : std::min(kBinCount - 1, static_cast<int>(v * kBinCount));
              ++pane.bins[bin];
            }
          }
        }

        if (wave) {
          const int col = column[x - bounds.x0];

          for (int c = 0; c < bands; ++c) {
            const int pos = c * columns + col;
            const int index = wave->channels.index(c);

            const auto v = values[index];
            peaks[pos] = std::max(peaks[pos], static_cast<double>(v));

            if (trace && (!rgb || v <= limit)) {
              const int py = pq ? pq_grid.rows[pq[index]] : rgb ? pq_spaced_plot_row_lookup(v, 0, height, limit) : signal_row(v, height);
              masks[col * pitch + c * channel_step + py] |= 1U << c;
            }
          }
        }
      });
    }
  };

  if (pool) {
    pool->run_static_indexed(columns, scan);
  } else {
    scan(0, columns, 0);
  }

  if (hist) {
    for (int c = 0; c < hist->channels.count(); ++c) {
      auto& data = hist->histograms[c];
      auto& pane = side ? data.right : data.left;
      pane.valid_total = static_cast<uint64_t>(width) * rows;

      for (const auto& part : partials) {
        pane.above_range += part[c].above_range;

        for (int i = 0; i < kBinCount; ++i) {
          pane.bins[i] += part[c].bins[i];
        }
      }
    }
  }

  if (wave) {
    if (!masks.empty()) {
      color_traces(*wave, side, masks, gain);
    }

    auto& stats = wave->stats[side];
    stats.distribution_row_stride = stride;
    stats.has_samples = true;

    if (!rgb) {
      const auto maximum = *std::max_element(peaks.begin(), peaks.begin() + columns);
      stats.signal_max = static_cast<float>(maximum - (wave->channels.index(0) == 0 ? 0.0 : 0.5));
    }

    stats.peak_rows.resize(peaks.size(), kNoPeak);

    for (size_t i = 0; i < peaks.size(); ++i) {
      const double v = peaks[i];
      if (v < 0) {
        continue;
      }

      if (rgb) {
        stats.peak_nits = std::max(stats.peak_nits, static_cast<float>(v));
      }

      if (rgb && v > limit) {
        stats.peak_rows[i] = kPeakAboveRange;
      } else if (job.options.waveform.intensity > 0) {
        stats.peak_rows[i] = rgb ? pq_spaced_plot_row_lookup(v, 0, height, limit) : signal_row(v, height);
      }
    }
  }
}
}  // namespace

void scan_channels(const NativeHdrWaveformJob& job, NativeHdrHistogramResult* hist, NativeHdrWaveformResult* wave) {
  if (wave) {
    if (job.pane_width <= 0 || job.pane_height <= 0 || job.left.frame->width != job.right.frame->width || job.left.frame->height != job.right.frame->height) {
      wave = nullptr;
    } else {
      const auto plots = plot_grid(wave->channels, job.options.waveform.display);
      const int height = std::max(1, job.pane_height / plots.rows);

      wave->width = 2 * plots.columns * std::max(1, job.pane_width / plots.columns);
      wave->height = plots.rows * height;
      wave->rgb.resize(static_cast<size_t>(wave->width) * wave->height * 3);

      if (job.options.waveform.graticule) {
        draw_grid(*wave, job.options.waveform.max_nits, height);
      }
    }
  }

  if (!hist && !wave) {
    return;
  }

  const bool rgb = (hist ? hist->channels : wave->channels).mode == ScopeColorMode::Rgb;

  for (int side : {0, 1}) {
    if (rgb) {
      scan_pane<true>(job, side, hist, wave);
    } else {
      scan_pane<false>(job, side, hist, wave);
    }
  }

  if (wave) {
    wave->ok = true;
  }
}

}  // namespace hdr_scope_job
