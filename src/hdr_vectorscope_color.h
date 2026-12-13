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

// BT.2111-2 Table 2 (PQ nominal 58% peak white, 10-bit code 602) and Table 3 (HLG nominal 75%, code 768).
// Chromatic bars keep the published high 10-bit codes; signal-zero chroma is RGB48 0 (table code 64 is
// narrow-range black only — not full-range chroma zero). Gray uses all three high codes. Signal levels are
// nonlinear R′G′B′ fractions after scaling to RGB48, not display luminance percent.
inline uint16_t scale_10_to_rgb48(const int code_10) {
  return static_cast<uint16_t>(std::lround(static_cast<double>(code_10) * 65535.0 / 1023.0));
}

inline ReferenceBar make_bar_rgb48(const char* name, uint16_t r, uint16_t g, uint16_t b) {
  const Bt2020CbCr xy = project_rgb48_signal(r, g, b);
  int cb_idx = 0;
  int cr_idx = 0;
  signal_to_bin_indices(xy.cb, xy.cr, cb_idx, cr_idx);
  return {name, r, g, b, xy.cb, xy.cr, cb_idx, cr_idx};
}

inline const std::array<ReferenceBar, 7>& reference_bars(const ReferenceTransfer transfer) {
  static const std::array<ReferenceBar, 7> pq = {{
      make_bar_rgb48("gray", scale_10_to_rgb48(602), scale_10_to_rgb48(602), scale_10_to_rgb48(602)),
      make_bar_rgb48("yellow", scale_10_to_rgb48(602), scale_10_to_rgb48(602), 0),
      make_bar_rgb48("cyan", 0, scale_10_to_rgb48(602), scale_10_to_rgb48(602)),
      make_bar_rgb48("green", 0, scale_10_to_rgb48(602), 0),
      make_bar_rgb48("magenta", scale_10_to_rgb48(602), 0, scale_10_to_rgb48(602)),
      make_bar_rgb48("red", scale_10_to_rgb48(602), 0, 0),
      make_bar_rgb48("blue", 0, 0, scale_10_to_rgb48(602)),
  }};
  static const std::array<ReferenceBar, 7> hlg = {{
      make_bar_rgb48("gray", scale_10_to_rgb48(768), scale_10_to_rgb48(768), scale_10_to_rgb48(768)),
      make_bar_rgb48("yellow", scale_10_to_rgb48(768), scale_10_to_rgb48(768), 0),
      make_bar_rgb48("cyan", 0, scale_10_to_rgb48(768), scale_10_to_rgb48(768)),
      make_bar_rgb48("green", 0, scale_10_to_rgb48(768), 0),
      make_bar_rgb48("magenta", scale_10_to_rgb48(768), 0, scale_10_to_rgb48(768)),
      make_bar_rgb48("red", scale_10_to_rgb48(768), 0, 0),
      make_bar_rgb48("blue", 0, 0, scale_10_to_rgb48(768)),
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