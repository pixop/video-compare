#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>
#include "difference_view.h"
#include "hdr_color.h"
#include "hdr_difference.h"

extern "C" {
#include <libavutil/frame.h>
}

namespace {

void check(const bool ok, const char* msg) {
  if (!ok) {
    throw std::runtime_error(msg);
  }
}

uint16_t pq_sample(const float nits) {
  return static_cast<uint16_t>(std::lround(hdr_color::linear_nits_to_pq_signal(nits) * 65535.0F));
}

struct SyntheticFrame {
  std::vector<uint16_t> pixels;
  AVFrame frame{};
  int id = 0;

  SyntheticFrame(const int w, const int h, const int frame_id, const AVColorTransferCharacteristic trc, const uint16_t fill) : id(frame_id) {
    pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3U);
    std::fill(pixels.begin(), pixels.end(), fill);

    frame.width = w;
    frame.height = h;
    frame.linesize[0] = w * 3 * static_cast<int>(sizeof(uint16_t));
    frame.data[0] = reinterpret_cast<uint8_t*>(pixels.data());
    frame.color_trc = trc;
    frame.color_primaries = AVCOL_PRI_BT2020;
  }

  void set_corner_hotspot(const float nits) {
    const uint16_t hot = pq_sample(nits);
    pixels[0] = pixels[1] = pixels[2] = hot;
  }
};

void test_equal_keys_require_fresh_estimates_on_input_swap() {
  SyntheticFrame left_a(64, 64, 1, AVCOL_TRC_SMPTE2084, pq_sample(40.0F));
  SyntheticFrame right_a(64, 64, 2, AVCOL_TRC_SMPTE2084, pq_sample(55.0F));
  SyntheticFrame left_b(64, 64, 3, AVCOL_TRC_SMPTE2084, pq_sample(500.0F));
  SyntheticFrame right_b(64, 64, 4, AVCOL_TRC_SMPTE2084, pq_sample(20.0F));

  left_b.set_corner_hotspot(900.0F);

  const float scale_a = hdr_difference::estimate_white_delta_nits(left_a.frame, right_a.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, {});
  const float scale_b = hdr_difference::estimate_white_delta_nits(left_b.frame, right_b.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, {});

  check(scale_a != scale_b, "production fresh estimates must differ when inputs differ despite equal PTS/generation keys");
  check(std::fabs(scale_b - scale_a) > 1.0F, "swapped inputs must change adaptive white-delta materially");
}

double median_ms(std::vector<double> samples) {
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

void bench_if_requested() {
  if (std::getenv("HDR_DIFF_BENCH") == nullptr) {
    return;
  }

  const struct Case {
    const char* tag;
    int w;
    int h;
    AVColorTransferCharacteristic trc;
    uint16_t fill_l;
    uint16_t fill_r;
  } cases[] = {
      {"1080p_PQ", 1920, 1080, AVCOL_TRC_SMPTE2084, pq_sample(80.0F), pq_sample(120.0F)},
      {"4K_PQ", 3840, 2160, AVCOL_TRC_SMPTE2084, pq_sample(80.0F), pq_sample(120.0F)},
      {"1080p_HLG", 1920, 1080, AVCOL_TRC_ARIB_STD_B67, 32768, 49152},
      {"4K_HLG", 3840, 2160, AVCOL_TRC_ARIB_STD_B67, 32768, 49152},
      {"1080p_SDR", 1920, 1080, AVCOL_TRC_BT709, 32768, 49152},
      {"4K_SDR", 3840, 2160, AVCOL_TRC_BT709, 32768, 49152},
  };

  constexpr int kRuns = 7;

  for (const auto& c : cases) {
    SyntheticFrame left(c.w, c.h, 1, c.trc, c.fill_l);
    SyntheticFrame right(c.w, c.h, 2, c.trc, c.fill_r);

    std::vector<double> estimate_only;
    std::vector<double> adaptive_upload;
    hdr_difference::Settings settings{difference_view::Mode::AbsLinear, true, 1.0F, 100.0F};
    settings.left_primaries = settings.right_primaries = AVCOL_PRI_BT2020;

    std::vector<uint16_t> out(static_cast<size_t>(c.w) * 4U);

    for (int run = 0; run < kRuns; ++run) {
      const auto t0 = std::chrono::steady_clock::now();
      const float scale = hdr_difference::estimate_white_delta_nits(left.frame, right.frame, c.trc, c.trc, true, {});
      const auto t1 = std::chrono::steady_clock::now();

      estimate_only.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
      settings.white_delta_nits = scale;

      const auto t2 = std::chrono::steady_clock::now();

      for (int y = 0; y < c.h; ++y) {
        const auto* l = reinterpret_cast<const uint16_t*>(left.frame.data[0] + y * left.frame.linesize[0]);
        const auto* r = reinterpret_cast<const uint16_t*>(right.frame.data[0] + y * right.frame.linesize[0]);

        hdr_difference::write_row(l, r, out.data(), c.w, c.trc, c.trc, settings);
      }

      const auto t3 = std::chrono::steady_clock::now();
      adaptive_upload.push_back(std::chrono::duration<double, std::milli>(t3 - t2).count() + estimate_only.back());
      (void)scale;
    }

    std::printf("BENCH synthetic CPU %s estimate_median=%.3f ms adaptive_upload_median=%.3f ms\n", c.tag, median_ms(estimate_only), median_ms(adaptive_upload));
  }
}

}  // namespace

int main() {
  try {
    test_equal_keys_require_fresh_estimates_on_input_swap();
    bench_if_requested();
    std::puts("test_hdr_difference_scale_cache: OK");

    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}