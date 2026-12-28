// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// FIPC/3.2 comparison pictures. No FFmpeg, SDL or scoring dependencies.
#pragma once

#include "fipc.hpp"

#include <iomanip>
#include <locale>
#include <sstream>

namespace fipc {

struct Rect {
  int x = 0, y = 0, w = 0, h = 0;

  bool empty() const { return !x && !y && !w && !h; }
  uint64_t pixels() const { return static_cast<uint64_t>(w) * h; }
  bool fits() const {
    return w > 0 && h > 0 && static_cast<uint64_t>(std::max(w, h)) <= max_dimension && pixels() <= max_pixels;
  }

  // Both rectangles have already been checked against the same canvas.
  Rect joined(Rect r) const {
    if (empty()) return r;
    if (r.empty()) return *this;
    const int left = std::min(x, r.x), top = std::min(y, r.y);
    return {left, top, std::max(x + w, r.x + r.w) - left, std::max(y + h, r.y + r.h) - top};
  }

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

inline std::string nr_error(const Picture& p, int depth, Rect paired) {
  const auto error = p.unsupported(depth);
  if (!error.empty()) return error;
  if (p.nr.empty()) return "no-visible-content";
  if (!p.active.contains(p.nr) || !paired.joined(p.nr).fits()) return "nr-region-too-large";
  // Bound the intermediate image when the model resizes the short edge to 384.
  if (std::max(p.nr.w, p.nr.h) > 32 * std::min(p.nr.w, p.nr.h)) return "extreme-aspect-ratio";
  return {};
}

inline std::string chipqa_error(const Picture& p) {
  if ((p.nr.w | p.nr.h) & 1) return "requires-even-dimensions";
  if (std::min(p.nr.w, p.nr.h) < 52) return "chipqa-needs-52x52";
  if (!p.hdr() && p.primaries != "bt709") return "requires-bt709";
  return {};
}

// CAMBI works on luma only. There is no chroma alignment or frame-rate constraint.
inline std::string cambi_error(const Picture& p) {
  if (std::min(p.nr.w, p.nr.h) < 216) return "cambi-needs-216x216";
  if (!p.hdr() && p.primaries != "bt709") return "requires-bt709";
  return {};
}

inline const char* cambi_eotf(const Picture& p) { return p.hdr() ? "pq" : "bt1886"; }

inline std::string effective_transfer(const Picture& p) {
  return p.transfer == "hlg" ? "pq" : p.transfer;
}

inline bool pu21(const std::string& metric) {
  return metric == "pu21-psnr" || metric == "pu21-ssim" || metric == "pu21-msssim";
}

inline bool cvvdp_renders_pq(const std::string& display) { return display == "standard_hdr_pq"; }

// The standard HLG display defines its own peak and gamma. For custom
// renderings, and for mixed HLG/PQ inputs, use a common PQ display instead.
inline std::string cvvdp_display(const Picture& a, const Picture& b, const std::string& requested) {
  if (a.hdr() != b.hdr()) return {};
  if (!a.hdr()) {
    if (requested == "auto") return "standard_fhd";
    return requested == "standard_fhd" || requested == "standard_4k" ? requested : "";
  }
  const auto native_hlg = [](const Picture& p) {
    return p.transfer == "hlg" && p.peak == 1000 && p.gamma > 1.199999 && p.gamma < 1.200001;
  };
  if (native_hlg(a) && native_hlg(b) && (requested == "auto" || requested == "standard_hdr_hlg"))
    return "standard_hdr_hlg";
  return requested == "auto" || cvvdp_renders_pq(requested) ? "standard_hdr_pq" : "";
}

// Applies after the worker has checked the individual pictures.
inline std::string domain_error(const Picture& a, const Picture& b, const std::string& metric) {
  if (a.hdr() != b.hdr()) return "mixed-sdr-hdr-use-builtin";
  // VMAF consumes PQ on both sides after HLG display conversion.
  if ((metric == "vmaf" || metric == "cvvdp") && a.hdr()) return {};
  if (pu21(metric)) return a.hdr() ? "" : "requires-hdr-pair";
  if (a.transfer != b.transfer || a.primaries != b.primaries) return "different-sample-domains";
  return {};
}

}  // namespace fipc
