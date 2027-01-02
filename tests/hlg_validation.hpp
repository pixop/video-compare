// Copyright (c) 2026 Pixop ApS. SPDX-License-Identifier: MIT
// Shared by the two implementations. hlg_reference.py generates the Decimal
// anchors. The sweep checks PQ in the opposite direction using the EOTF at
// half-code boundaries, independently of the implementations' encoders.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace hlg_validation {
using Codes = std::array<uint16_t, 3>;
using Light = std::array<double, 3>;

inline double pq_light(double signal) {
  const double p = std::pow(signal, 32.0 / 2523);
  return 10000 * std::pow(std::max(0.0, 4096 * p - 3424) / (32 * (2413 - 2392 * p)), 16384.0 / 2610);
}

inline double scene(uint16_t code) {
  if (code == 65535) return 1;
  const double x = code / 65535.0;
  if (x <= 0.5) return x * x / 3;
  constexpr double a = 0.17883277;
  return (4 * a * std::expm1((x - 0.5) / a) + 1) / 12;
}

template <class Transform>
int run(const char* fixture, double tolerance) {
  std::ifstream in(fixture);
  std::string header;
  if (!std::getline(in, header)) throw std::runtime_error("missing HLG fixture");
  std::vector<double> boundaries;
  for (int i = 0; i < 65535; ++i) boundaries.push_back(pq_light((i + 0.5) / 65535));
  int peak, last_peak = 0, anchors = 0, samples = 0, max_error = 0, reversals = 0;
  double gamma, max_nits_error = 0;
  Light nits;
  Codes rgb, pq;
  while (in >> peak >> gamma >> rgb[0] >> rgb[1] >> rgb[2] >> nits[0] >> nits[1] >> nits[2] >> pq[0] >> pq[1] >> pq[2]) {
    const Transform render(peak, gamma);
    auto check = [&](Codes input, Light expected, Codes codes) {
      auto actual = render.display(input);
      const auto encoded = render.pq(input);
      ++samples;
      for (int c = 0; c < 3; ++c) {
        const double d = std::abs(actual[c] - expected[c]);
        if (!(d <= tolerance * expected[c] + 1.e-12) || (expected[c] == 0 && (actual[c] != 0 || encoded[c] != 0))) {
          std::cerr << "peak " << peak << " rgb " << input[0] << " " << input[1] << " " << input[2]
                    << " channel " << c << " expected " << expected[c] << " nits, error " << d << "\n";
          throw std::runtime_error("HLG display light");
        }
        max_nits_error = std::max(max_nits_error, d);
        max_error = std::max(max_error, std::abs(int(encoded[c]) - int(codes[c])));
      }
      return encoded;
    };
    check(rgb, nits, pq);
    ++anchors;
    if (peak == last_peak) continue;
    last_peak = peak;
    int previous = 0;
    for (int i = 0; i <= 65535; ++i) {
      const auto v = static_cast<uint16_t>(i);
      const double l = peak * std::pow(scene(v), gamma);
      const auto code = static_cast<uint16_t>(std::upper_bound(boundaries.begin(), boundaries.end(), l) - boundaries.begin());
      auto result = check({v, v, v}, {l, l, l}, {code, code, code});
      if (result[0] != result[1] || result[1] != result[2]) throw std::runtime_error("neutral tint");
      if (result[0] < previous) ++reversals;
      previous = result[0];
    }
    // A repeatable walk through unequal channels exercises the common OOTF gain.
    for (int i = 0; i < 4096; ++i) {
      const Codes input{{uint16_t(i * 8191), uint16_t(i * 32749 + 1), uint16_t(i * 127 + 17)}};
      Light expected{{scene(input[0]), scene(input[1]), scene(input[2])}};
      const double y = (2627 * expected[0] + 6780 * expected[1] + 593 * expected[2]) / 10000;
      const double yd = peak * std::pow(y, gamma);
      Codes codes{};
      for (int c = 0; c < 3; ++c) {
        expected[c] = expected[c] / y * yd;
        codes[c] = static_cast<uint16_t>(std::upper_bound(boundaries.begin(), boundaries.end(), expected[c]) - boundaries.begin());
      }
      check(input, expected, codes);
    }
  }
  std::cout << "HLG -> PQ " << samples << " pixels, max absolute error " << max_nits_error
            << " nits, " << max_error << " PQ codes, " << reversals << " ramp reversals\n";
  return anchors == 120 && samples == 696440 && max_error <= 1 && reversals == 0 ? 0 : 1;
}
}  // namespace hlg_validation
