// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// Input rules shared by file scoring, the frame worker and FIPC clients.
#pragma once

namespace pixvqa {

// Integer frame rate used by FFmpeg's xpsnr filter: trunc(num/den) toward zero.
// Order is 1 when that integer is < 32, otherwise 2.
inline int xpsnr_integer_rate(int num, int den) {
  if (den == 0) return 0;
  return num / den;
}

inline int xpsnr_temporal_order(int integer_rate) { return integer_rate < 32 ? 1 : 2; }

inline bool vmaf_geometry(int w, int h) {
  return (w == 1920 && h == 1080) || (w == 3840 && h == 2160);
}

constexpr const char* vmaf_hdr_color = "limited:bt2020:pq:bt2020nc";

// VMAF, CAMBI and XPSNR reduce RGB48 to ten bits and keep RGB24 at eight.
inline int depth_8_or_10(int rgb_depth) { return rgb_depth == 16 ? 10 : rgb_depth; }

}  // namespace pixvqa
