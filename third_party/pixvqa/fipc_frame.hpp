// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// FIPC/3.1 comparison pictures. No FFmpeg, SDL or scoring dependencies.
#pragma once

#include "fipc.hpp"

#include <iomanip>
#include <locale>
#include <sstream>

namespace fipc {

struct Rect {
  int x = 0, y = 0, w = 0, h = 0;

  bool contains(Rect r) const {
    return r.x >= x && r.y >= y && r.w > 0 && r.h > 0 &&
           r.x - x <= w - r.w && r.y - y <= h - r.h;
  }

  std::string str() const {
    return std::to_string(x) + ":" + std::to_string(y) + ":" + std::to_string(w) + ":" + std::to_string(h);
  }
};

struct Picture {
  Rect active, nr;
  std::string transfer, primaries, matrix, source_range, rgb_range;
  int source_depth = 0, rgb_depth = 0;
  double applied_gain = 1, white = 100, peak = 1000, gamma = 1.2;

  bool hdr() const { return transfer == "pq" || transfer == "hlg"; }

  std::string color() const {
    return primaries + ":" + matrix + ":" + source_range + ":" + std::to_string(source_depth) +
           ":" + rgb_range + ":" + std::to_string(rgb_depth);
  }

  std::string levels() const {
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s << std::setprecision(std::numeric_limits<double>::max_digits10)
      << applied_gain << ':' << white << ':' << peak << ':' << gamma;
    return s.str();
  }

  // Color interpretation is independent of geometry and negotiated metric.
  std::string unsupported(int depth) const {
    if (rgb_range != "full" || rgb_depth != depth) return "requires-full-range-rgb-at-wire-depth";
    if (source_depth < 1 || source_depth > 32 || (source_range != "limited" && source_range != "full"))
      return "unknown-source-range-or-depth";
    if (hdr()) {
      if (depth != 16) return "requires-rgb48le-for-hdr";
      if (primaries != "bt2020" || (matrix != "bt2020nc" && matrix != "rgb"))
        return "requires-bt2020-hdr";
    } else {
      if (transfer != "bt709" && transfer != "srgb" && transfer != "smpte170m" &&
          transfer != "gamma22" && transfer != "gamma28") return "unsupported-transfer";
      if (primaries != "bt709" && primaries != "smpte170m" && primaries != "bt470bg")
        return "unsupported-sdr-primaries";
      if (matrix != "bt709" && matrix != "rgb" && matrix != "smpte170m" && matrix != "bt470bg")
        return "unsupported-sdr-matrix";
    }
    return {};
  }
};

inline bool pu21(const std::string& metric) {
  return metric == "pu21-psnr" || metric == "pu21-ssim" || metric == "pu21-msssim";
}

// Applies after the worker has checked the individual pictures.
inline std::string domain_error(const Picture& a, const Picture& b, const std::string& metric) {
  if (a.hdr() != b.hdr()) return "mixed-sdr-hdr-use-builtin";
  if (pu21(metric)) return a.hdr() ? "" : "requires-hdr-pair";
  if (a.transfer != b.transfer || a.primaries != b.primaries) return "different-sample-domains";
  return {};
}

}  // namespace fipc
