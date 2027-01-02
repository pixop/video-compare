#include "hdr_color.h"
#include "hlg_validation.hpp"

namespace {
using hlg_validation::Codes;

struct Preview {
  hdr_color::HlgReference hlg;

  Preview(int peak, double gamma) : hlg(static_cast<float>(peak)) {
    if (std::abs(hlg.system_gamma() - gamma) > 1e-7) {
      throw std::runtime_error("incorrect peak to gamma mapping");
    }
  }

  std::array<float, 3> display(Codes rgb) const { return hdr_color::hlg_rgb48_pixel_to_display_linear_nits(rgb[0], rgb[1], rgb[2], hlg); }

  Codes pq(Codes rgb) const { return hdr_color::linear_bt2020_nits_to_pq_rgb48(display(rgb)); }
};
}  // namespace

int main() {
  return hlg_validation::run<Preview>("tests/fixtures/hlg_pq.tsv", 4.e-6);
}
