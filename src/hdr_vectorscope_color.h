#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace hdr_vectorscope_color {

// BT.2100 Table 6 non-constant-luminance R'G'B' to Cb/Cr (signal chroma, no EOTF/OOTF).
constexpr float kCbDivisor = 1.8814F;
constexpr float kCrDivisor = 1.4746F;
constexpr float kAxisMin = -0.5F;
constexpr float kAxisMax = 0.5F;
constexpr int kGridSize = 257;
constexpr int kNeutralIndex = 128;
constexpr int kMaxBinIndex = kGridSize - 1;
constexpr float kInvAxisSpan = 1.0F / (kAxisMax - kAxisMin);  // 1.0

struct Bt2020CbCr {
  float cb{0.0F};
  float cr{0.0F};
};

// Normalize RGB48 full-range nonlinear samples and project to signed BT.2020 Cb/Cr.
inline Bt2020CbCr project_rgb48_signal(uint16_t r, uint16_t g, uint16_t b) {
  const float rp = static_cast<float>(r) / 65535.0F;
  const float gp = static_cast<float>(g) / 65535.0F;
  const float bp = static_cast<float>(b) / 65535.0F;
  const float y = 0.2627F * rp + 0.6780F * gp + 0.0593F * bp;
  return {(bp - y) / kCbDivisor, (rp - y) / kCrDivisor};
}

inline int signal_to_bin_index(float signal) {
  const float clamped = std::max(kAxisMin, std::min(signal, kAxisMax));
  const int idx = static_cast<int>(std::lround((clamped - kAxisMin) * kInvAxisSpan * static_cast<float>(kMaxBinIndex)));
  return std::max(0, std::min(kMaxBinIndex, idx));
}

inline void signal_to_bin_indices(float cb, float cr, int& cb_idx, int& cr_idx) {
  cb_idx = signal_to_bin_index(cb);
  cr_idx = signal_to_bin_index(cr);
}

inline int flat_bin_index(int cb_idx, int cr_idx) { return cr_idx * kGridSize + cb_idx; }

enum class ReferenceTransfer { Pq58, Hlg75 };

struct ReferenceBar {
  const char* name;
  uint16_t r;
  uint16_t g;
  uint16_t b;
  float cb;
  float cr;
  int cb_idx;
  int cr_idx;
};

// BT.2111-2 Table 2 (10-bit full-range PQ @ 58% peak white = 602) and Table 3 (HLG @ 75% = 768),
// scaled to RGB48 full range. Values transcribed independently of the production projection.
inline uint16_t scale_10_to_16(const int code_10) {
  return static_cast<uint16_t>(std::lround(static_cast<double>(code_10) * 65535.0 / 1023.0));
}

inline ReferenceBar make_bar(const char* name, int r10, int g10, int b10) {
  const uint16_t r = scale_10_to_16(r10);
  const uint16_t g = scale_10_to_16(g10);
  const uint16_t b = scale_10_to_16(b10);
  const Bt2020CbCr xy = project_rgb48_signal(r, g, b);
  int cb_idx = 0;
  int cr_idx = 0;
  signal_to_bin_indices(xy.cb, xy.cr, cb_idx, cr_idx);
  return {name, r, g, b, xy.cb, xy.cr, cb_idx, cr_idx};
}

inline const std::array<ReferenceBar, 7>& reference_bars(const ReferenceTransfer transfer) {
  static const std::array<ReferenceBar, 7> pq = {{
      make_bar("gray", 602, 602, 602),
      make_bar("yellow", 602, 602, 64),
      make_bar("cyan", 64, 602, 602),
      make_bar("green", 64, 602, 64),
      make_bar("magenta", 602, 64, 602),
      make_bar("red", 602, 64, 64),
      make_bar("blue", 64, 64, 602),
  }};
  static const std::array<ReferenceBar, 7> hlg = {{
      make_bar("gray", 768, 768, 768),
      make_bar("yellow", 768, 768, 64),
      make_bar("cyan", 64, 768, 768),
      make_bar("green", 64, 768, 64),
      make_bar("magenta", 768, 64, 768),
      make_bar("red", 768, 64, 64),
      make_bar("blue", 64, 64, 768),
  }};
  return transfer == ReferenceTransfer::Pq58 ? pq : hlg;
}

// Plot pixel position for a bin index within a square plot (Cb right, Cr up; invert Y for drawing).
inline int plot_x_for_cb_index(int cb_idx, int plot_x, int plot_size) {
  return plot_x + static_cast<int>(std::lround(static_cast<float>(cb_idx) / static_cast<float>(kMaxBinIndex) * static_cast<float>(plot_size - 1)));
}

inline int plot_y_for_cr_index(int cr_idx, int plot_y, int plot_size) {
  return plot_y + plot_size - 1 - static_cast<int>(std::lround(static_cast<float>(cr_idx) / static_cast<float>(kMaxBinIndex) * static_cast<float>(plot_size - 1)));
}

}  // namespace hdr_vectorscope_color