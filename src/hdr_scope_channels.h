#pragma once

#include "hdr_scope_waveform_result.h"

namespace hdr_scope_job {

struct PlotGrid {
  int columns;
  int rows;
  bool overlay;

  int count() const { return columns * rows; }
};

inline PlotGrid plot_grid(const ChannelLayout& channels, hdr_scope::DisplayMode mode) {
  const int count = channels.count();

  return {mode == hdr_scope::DisplayMode::Parade ? count : 1, mode == hdr_scope::DisplayMode::Stack ? count : 1, count > 1 && mode == hdr_scope::DisplayMode::Overlay};
}

struct Channel {
  const char* name;
  uint8_t r, g, b;
};

inline Channel channel(const ChannelLayout& layout, int plot) {
  constexpr Channel rgb[] = {{"R", 255, 115, 115}, {"G", 102, 222, 141}, {"B", 119, 164, 255}};
  constexpr Channel yuv[] = {{"Y′", 222, 228, 238}, {"Cb", 92, 206, 250}, {"Cr", 247, 139, 199}};

  return (layout.mode == ScopeColorMode::Rgb ? rgb : yuv)[layout.index(plot)];
}

// Bits 0, 1, 2 identify the channels present at the same point. Use the same
// colors for bars, distributions and peak lines, independent of draw order.
Channel overlay_color(const ChannelLayout& layout, unsigned mask);

// Histogram and waveform can share the conversion when their modes match.
// Pass nullptr for an output that isn't requested.
void scan_channels(const NativeHdrWaveformJob& job, NativeHdrHistogramResult* histogram, NativeHdrWaveformResult* waveform);

}  // namespace hdr_scope_job
