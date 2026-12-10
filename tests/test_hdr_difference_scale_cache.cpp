#include "difference_view.h"
#include "hdr_color.h"
#include "hdr_difference.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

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

  std::string key() const { return "0:0"; }

  void set_corner_hotspot(const float nits) {
    const uint16_t hot = pq_sample(nits);
    pixels[0] = pixels[1] = pixels[2] = hot;
  }
};

void test_key_only_cache_collides_on_input_swap() {
  SyntheticFrame left_a(64, 64, 1, AVCOL_TRC_SMPTE2084, pq_sample(40.0F));
  SyntheticFrame right_a(64, 64, 2, AVCOL_TRC_SMPTE2084, pq_sample(55.0F));
  SyntheticFrame left_b(64, 64, 3, AVCOL_TRC_SMPTE2084, pq_sample(500.0F));
  SyntheticFrame right_b(64, 64, 4, AVCOL_TRC_SMPTE2084, pq_sample(20.0F));
  left_b.set_corner_hotspot(900.0F);
  const std::string key = "0:0";
  hdr_difference::KeyOnlyAdaptiveWhiteDeltaCache unsafe;
  const float first = unsafe.get_or_estimate(key, key, left_a.frame, right_a.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, 100.0F);
  const float reused = unsafe.get_or_estimate(key, key, left_b.frame, right_b.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, 100.0F);
  check(reused == first, "key-only cache must not be trusted across different inputs with the same key");
  const float expected_b = hdr_difference::estimate_white_delta_nits(left_b.frame, right_b.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, 100.0F);
  check(std::fabs(reused - expected_b) > 1.0F, "key-only reuse must diverge from a fresh estimate on swapped inputs");
}

void test_safe_cache_invalidates_swap_and_transfer() {
  SyntheticFrame left_a(48, 48, 1, AVCOL_TRC_SMPTE2084, pq_sample(40.0F));
  SyntheticFrame right_a(48, 48, 2, AVCOL_TRC_SMPTE2084, pq_sample(55.0F));
  SyntheticFrame left_b(48, 48, 3, AVCOL_TRC_SMPTE2084, pq_sample(500.0F));
  left_b.set_corner_hotspot(900.0F);
  const std::string key = "0:0";
  hdr_difference::AdaptiveWhiteDeltaCache safe;
  const float a = safe.get_or_estimate(key, key, left_a.frame, right_a.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, 100.0F);
  const float cached = safe.get_or_estimate(key, key, left_a.frame, right_a.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, 100.0F);
  check(a == cached, "safe cache must hit on repeated frames");
  const float swapped = safe.get_or_estimate(key, key, left_b.frame, right_a.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, false, 100.0F);
  check(swapped != cached, "pointer change must bypass stale adaptive scale");

  left_a.frame.color_trc = AVCOL_TRC_BT709;
  const float transfer_change = safe.get_or_estimate(key, key, left_a.frame, right_a.frame, AVCOL_TRC_BT709, AVCOL_TRC_SMPTE2084, false, 100.0F);
  check(transfer_change != swapped, "transfer change must invalidate adaptive scale");
}

void test_safe_cache_repeated_frame_pointer_ok() {
  SyntheticFrame left(32, 32, 1, AVCOL_TRC_SMPTE2084, pq_sample(80.0F));
  SyntheticFrame right(32, 32, 2, AVCOL_TRC_SMPTE2084, pq_sample(120.0F));
  hdr_difference::AdaptiveWhiteDeltaCache safe;
  const std::string key = "0:0";
  const float first = safe.get_or_estimate(key, key, left.frame, right.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, true, 100.0F);
  const float second = safe.get_or_estimate(key, key, left.frame, right.frame, AVCOL_TRC_SMPTE2084, AVCOL_TRC_SMPTE2084, true, 100.0F);
  check(first == second, "repeated frame pointers may reuse scale when pixels unchanged");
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
    std::vector<double> uncached_rows;
    std::vector<double> safe_cached_rows;
    hdr_difference::Settings settings{difference_view::Mode::AbsLinear, true, 1.0F, 100.0F};
    settings.left_primaries = settings.right_primaries = AVCOL_PRI_BT2020;
    std::vector<uint16_t> out(static_cast<size_t>(c.w) * 4U);
    for (int run = 0; run < kRuns; ++run) {
      const auto t0 = std::chrono::steady_clock::now();
      const float scale = hdr_difference::estimate_white_delta_nits(left.frame, right.frame, c.trc, c.trc, true, 100.0F);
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
      uncached_rows.push_back(std::chrono::duration<double, std::milli>(t3 - t2).count() + estimate_only.back());

      hdr_difference::AdaptiveWhiteDeltaCache cache;
      const auto t4 = std::chrono::steady_clock::now();
      settings.white_delta_nits = cache.get_or_estimate(left.key(), right.key(), left.frame, right.frame, c.trc, c.trc, true, 100.0F);
      for (int y = 0; y < c.h; ++y) {
        const auto* l = reinterpret_cast<const uint16_t*>(left.frame.data[0] + y * left.frame.linesize[0]);
        const auto* r = reinterpret_cast<const uint16_t*>(right.frame.data[0] + y * right.frame.linesize[0]);
        settings.white_delta_nits = cache.get_or_estimate(left.key(), right.key(), left.frame, right.frame, c.trc, c.trc, true, 100.0F);
        hdr_difference::write_row(l, r, out.data(), c.w, c.trc, c.trc, settings);
      }
      const auto t5 = std::chrono::steady_clock::now();
      safe_cached_rows.push_back(std::chrono::duration<double, std::milli>(t5 - t4).count());
      (void)scale;
    }
    std::printf("BENCH synthetic CPU %s estimate_median=%.3f ms adaptive_upload_median=%.3f ms safe_cached_upload_median=%.3f ms\n", c.tag, median_ms(estimate_only),
                median_ms(uncached_rows), median_ms(safe_cached_rows));
  }
}

}  // namespace

int main() {
  try {
    test_key_only_cache_collides_on_input_swap();
    test_safe_cache_invalidates_swap_and_transfer();
    test_safe_cache_repeated_frame_pointer_ok();
    bench_if_requested();
    std::puts("test_hdr_difference_scale_cache: OK");
    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}