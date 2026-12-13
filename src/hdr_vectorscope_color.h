#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace hdr_vectorscope_color {

// BT.2100 Table 6 non-constant-luminance R'G'B' to Cb/Cr (signal chroma, no EOTF/OOTF).
// Decimal BT.2100 Table 6 coefficients. Keep these as double so bin edges are not
// the widened value of an already-rounded float (1.8814f is not 1.8814).
constexpr double kKr = 0.2627;
constexpr double kKg = 0.6780;
constexpr double kKb = 0.0593;
constexpr double kCbDivisor = 1.8814;
constexpr double kCrDivisor = 1.4746;
constexpr float kAxisMin = -0.5F;
constexpr float kAxisMax = 0.5F;
constexpr int kGridSize = 257;
constexpr int kNeutralIndex = 128;
constexpr int kMaxBinIndex = kGridSize - 1;
constexpr float kInvAxisSpan = 1.0F / (kAxisMax - kAxisMin);  // 1.0

// BT.2111-2 published 10-bit bar codes (signal levels, not display luminance percent).
constexpr int kBt2111HlgNrPeakCode = 721;  // Table 2 narrow-range 75%
constexpr int kBt2111PqFrPeakCode = 593;   // Table 4 full-range ~58%
constexpr int kBt2111NrZeroCode = 64;      // narrow-range black pedestal → signal zero in RGB48

struct Bt2020CbCr {
  double cb{0.0};
  double cr{0.0};
};

inline int signal_to_bin_index_double(double signal) {
  const double clamped = std::max(static_cast<double>(kAxisMin), std::min(signal, static_cast<double>(kAxisMax)));
  const int idx = static_cast<int>(std::lround((clamped - static_cast<double>(kAxisMin)) * static_cast<double>(kInvAxisSpan) * static_cast<double>(kMaxBinIndex)));
  return std::max(0, std::min(kMaxBinIndex, idx));
}

inline void project_rgb48_to_bin_indices(uint16_t r, uint16_t g, uint16_t b, int& cb_idx, int& cr_idx) {
  const double rp = static_cast<double>(r) / 65535.0;
  const double gp = static_cast<double>(g) / 65535.0;
  const double bp = static_cast<double>(b) / 65535.0;
  const double y = kKr * rp + kKg * gp + kKb * bp;
  const double cb = (bp - y) / kCbDivisor;
  const double cr = (rp - y) / kCrDivisor;
  cb_idx = signal_to_bin_index_double(cb);
  cr_idx = signal_to_bin_index_double(cr);
}

// Float projection for display/reference coordinates (bins use project_rgb48_to_bin_indices).
inline Bt2020CbCr project_rgb48_signal(uint16_t r, uint16_t g, uint16_t b) {
  const double rp = static_cast<double>(r) / 65535.0;
  const double gp = static_cast<double>(g) / 65535.0;
  const double bp = static_cast<double>(b) / 65535.0;
  const double y = kKr * rp + kKg * gp + kKb * bp;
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
  double cb;
  double cr;
  int cb_idx;
  int cr_idx;
};

// Table 2 narrow-range: signal R′=(code−64)/876 for code>64; zero pedestal → RGB48 0.
inline uint16_t bt2111_nr_code_to_rgb48(const int code_10) {
  if (code_10 <= kBt2111NrZeroCode) {
    return 0;
  }
  const double rp = (static_cast<double>(code_10) - 64.0) / 876.0;
  return static_cast<uint16_t>(std::lround(std::min(1.0, std::max(0.0, rp)) * 65535.0));
}

// Table 4 full-range: signal R′=code/1023.
inline uint16_t bt2111_fr_code_to_rgb48(const int code_10) {
  const double rp = static_cast<double>(code_10) / 1023.0;
  return static_cast<uint16_t>(std::lround(std::min(1.0, std::max(0.0, rp)) * 65535.0));
}

inline ReferenceBar make_bar_rgb48(const char* name, uint16_t r, uint16_t g, uint16_t b) {
  const Bt2020CbCr xy = project_rgb48_signal(r, g, b);
  int cb_idx = 0;
  int cr_idx = 0;
  project_rgb48_to_bin_indices(r, g, b, cb_idx, cr_idx);
  return {name, r, g, b, xy.cb, xy.cr, cb_idx, cr_idx};
}

inline const std::array<ReferenceBar, 7>& reference_bars(const ReferenceTransfer transfer) {
  static const std::array<ReferenceBar, 7> pq = {{
      make_bar_rgb48("gray", bt2111_fr_code_to_rgb48(593), bt2111_fr_code_to_rgb48(593), bt2111_fr_code_to_rgb48(593)),
      make_bar_rgb48("yellow", bt2111_fr_code_to_rgb48(593), bt2111_fr_code_to_rgb48(593), 0),
      make_bar_rgb48("cyan", 0, bt2111_fr_code_to_rgb48(593), bt2111_fr_code_to_rgb48(593)),
      make_bar_rgb48("green", 0, bt2111_fr_code_to_rgb48(593), 0),
      make_bar_rgb48("magenta", bt2111_fr_code_to_rgb48(593), 0, bt2111_fr_code_to_rgb48(593)),
      make_bar_rgb48("red", bt2111_fr_code_to_rgb48(593), 0, 0),
      make_bar_rgb48("blue", 0, 0, bt2111_fr_code_to_rgb48(593)),
  }};
  static const std::array<ReferenceBar, 7> hlg = {{
      make_bar_rgb48("gray", bt2111_nr_code_to_rgb48(721), bt2111_nr_code_to_rgb48(721), bt2111_nr_code_to_rgb48(721)),
      make_bar_rgb48("yellow", bt2111_nr_code_to_rgb48(721), bt2111_nr_code_to_rgb48(721), 0),
      make_bar_rgb48("cyan", 0, bt2111_nr_code_to_rgb48(721), bt2111_nr_code_to_rgb48(721)),
      make_bar_rgb48("green", 0, bt2111_nr_code_to_rgb48(721), 0),
      make_bar_rgb48("magenta", bt2111_nr_code_to_rgb48(721), 0, bt2111_nr_code_to_rgb48(721)),
      make_bar_rgb48("red", bt2111_nr_code_to_rgb48(721), 0, 0),
      make_bar_rgb48("blue", 0, 0, bt2111_nr_code_to_rgb48(721)),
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