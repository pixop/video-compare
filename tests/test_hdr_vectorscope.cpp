#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_waveform.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "row_workers.h"
extern "C" {
#include <libavutil/imgutils.h>
}

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

void check(bool ok, const char* msg) {
  if (!ok) {
    throw std::runtime_error(msg);
  }
}

struct FrameHolder {
  AVFrame* frame{nullptr};

  FrameHolder(int w, int h, AVColorTransferCharacteristic trc, AVColorPrimaries primaries = AVCOL_PRI_BT2020) {
    frame = av_frame_alloc();
    frame->width = w;
    frame->height = h;
    frame->format = AV_PIX_FMT_RGB48LE;
    frame->color_trc = trc;
    frame->color_primaries = primaries;
    frame->color_range = AVCOL_RANGE_JPEG;

    av_frame_get_buffer(frame, 32);
  }

  ~FrameHolder() { av_frame_free(&frame); }

  void fill_rgb(uint16_t r, uint16_t g, uint16_t b) {
    for (int y = 0; y < frame->height; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);

      for (int x = 0; x < frame->width; ++x) {
        row[x * 3 + 0] = r;
        row[x * 3 + 1] = g;
        row[x * 3 + 2] = b;
      }
    }
  }
};

hdr_luminance_waveform::WaveformHorizon full_horizon(const AVFrame& frame) {
  return hdr_luminance_waveform::shared_waveform_horizon(frame.width, frame.height, 0, 0, frame.width, frame.height);
}

bool pane_vectorscopes_equal(const hdr_vectorscope::PaneVectorscope& a, const hdr_vectorscope::PaneVectorscope& b) {
  return a.bins == b.bins && a.valid_total == b.valid_total;
}

bool bins_sum_to_valid(const hdr_vectorscope::PaneVectorscope& pane) {
  uint64_t sum = 0;

  for (uint64_t c : pane.bins) {
    sum += c;
  }

  return sum == pane.valid_total;
}

bool dispatch_slots_are(const int active) {
  const auto& slots = hdr_vectorscope::last_vectorscope_dispatch_slots();

  for (int i = 0; i < 4; ++i) {
    if (slots[static_cast<size_t>(i)] != (i < active ? 1 : 0)) {
      return false;
    }
  }

  return true;
}

uint16_t pq_sample(const float nits) {
  const float pq = hdr_color::linear_nits_to_pq_signal(nits);

  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, pq)) * 65535.0F));
}

uint16_t encode_hlg_scene(const float scene) {
  constexpr float kA = 0.17883277F;
  constexpr float kB = 0.28466892F;
  constexpr float kC = 0.55991073F;

  const float linear = std::min(1.0F, std::max(0.0F, scene));
  const float signal = (linear <= (1.0F / 12.0F)) ? std::sqrt(3.0F * linear) : (kA * std::log(12.0F * linear - kB) + kC);

  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, signal)) * 65535.0F));
}

uint16_t encode_bt709_linear(const float linear) {
  const float signal = std::pow(std::min(1.0F, std::max(0.0F, linear)), 1.0F / 2.4F);

  return static_cast<uint16_t>(std::lround(signal * 65535.0F));
}

uint16_t encode_scene_channel(const AVColorTransferCharacteristic trc, const float relative) {
  const float clamped = std::min(1.0F, std::max(0.0F, relative));

  if (trc == AVCOL_TRC_SMPTE2084) {
    return pq_sample(std::pow(clamped, 2.2F) * 4000.0F);
  }
  if (trc == AVCOL_TRC_ARIB_STD_B67) {
    return encode_hlg_scene(clamped);
  }

  return encode_bt709_linear(clamped);
}

void fill_encoded_scene(FrameHolder& frame, const int seed) {
  const int width = frame.frame->width;
  const int height = frame.frame->height;

  const AVColorTransferCharacteristic trc = frame.frame->color_trc;

  for (int y = 0; y < height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);
    const float fy = (static_cast<float>(y) + static_cast<float>(seed * 13)) / static_cast<float>(std::max(1, height));
    const int band = (y * 5) / std::max(1, height);

    const float shade = band == 0 ? 0.04F : (band == 1 ? 0.22F : (band == 2 ? 0.55F : (band == 3 ? 0.90F : 1.0F)));

    for (int x = 0; x < width; ++x) {
      const float fx = static_cast<float>((x * 3 + seed * 97) % std::max(1, width)) / static_cast<float>(std::max(1, width));

      float r = shade * (0.35F + 0.65F * fx);
      float g = shade * (0.20F + 0.80F * (1.0F - fx));
      float b = shade * (0.15F + 0.85F * fy);

      if (band >= 4) {
        const int stripe = x % 32;
        const float peak = stripe < 4 ? 0.0F : (stripe >= 28 ? 1.0F : shade);

        r = g = b = peak;

        if (trc == AVCOL_TRC_SMPTE2084 && stripe >= 28) {
          row[x * 3 + 0] = pq_sample(10000.0F);
          row[x * 3 + 1] = pq_sample(10000.0F);
          row[x * 3 + 2] = pq_sample(10000.0F);
          continue;
        }
      }

      row[x * 3 + 0] = encode_scene_channel(trc, r);
      row[x * 3 + 1] = encode_scene_channel(trc, g);
      row[x * 3 + 2] = encode_scene_channel(trc, b);
    }
  }
}

int production_dispatch_slots(const int rows, const int width) {
  if (rows < 128 || width <= 0) {
    return 0;
  }
  if (static_cast<long long>(rows) * static_cast<long long>(width) < 512LL * 512LL) {
    return 0;
  }

  const unsigned hc = std::thread::hardware_concurrency();
  if (hc == 0U) {
    return 0;
  }

  const int budget = std::min(4, static_cast<int>(hc / 2));
  if (budget < 2) {
    return 0;
  }

  return std::min(budget, rows);
}

int64_t median_us(std::vector<int64_t>& samples) {
  if (samples.empty()) {
    return 0;
  }

  std::sort(samples.begin(), samples.end());

  return samples[samples.size() / 2];
}

int64_t spread_us(const std::vector<int64_t>& samples) {
  if (samples.empty()) {
    return 0;
  }

  const auto mm = std::minmax_element(samples.begin(), samples.end());

  return *mm.second - *mm.first;
}

int64_t percentile_us(std::vector<int64_t> samples, const double fraction) {
  if (samples.empty()) {
    return 0;
  }

  std::sort(samples.begin(), samples.end());
  const size_t rank = static_cast<size_t>(std::ceil(fraction * static_cast<double>(samples.size())));

  const size_t index = std::min(samples.size() - 1, rank == 0 ? 0 : rank - 1);

  return samples[index];
}

void test_neutral_centers() {
  FrameHolder pq(8, 8, AVCOL_TRC_SMPTE2084);
  const uint16_t gray = 32768;

  pq.fill_rgb(gray, gray, gray);

  hdr_vectorscope::PaneVectorscope pane;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, full_horizon(*pq.frame), ConversionFit::Stretch, pq.frame->width, pq.frame->height, pane);
  check(pane.valid_total == static_cast<uint64_t>(pq.frame->width * pq.frame->height), "neutral valid total");

  const int neutral = hdr_vectorscope::kNeutralBin + hdr_vectorscope::kNeutralBin * hdr_vectorscope::kGridSize;
  check(pane.bins[static_cast<size_t>(neutral)] == pane.valid_total, "neutral PQ centers");
}

void test_rgb_endpoints() {
  FrameHolder pq(4, 4, AVCOL_TRC_SMPTE2084);
  pq.fill_rgb(65535, 0, 0);

  hdr_vectorscope::PaneVectorscope red;

  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, full_horizon(*pq.frame), ConversionFit::Stretch, pq.frame->width, pq.frame->height, red);

  float cb = 0.0F;
  float cr = 0.0F;

  hdr_vectorscope::bt2020_rgb_unit_to_cb_cr(1.0F, 0.0F, 0.0F, cb, cr);
  const int idx = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::quantize_cb_cr_axis_to_bin(cb), hdr_vectorscope::quantize_cb_cr_axis_to_bin(cr));

  check(red.bins[static_cast<size_t>(idx)] == red.valid_total, "full red bin");
  check(cb < 0.0F && cr > 0.45F, "full red Cb/Cr signs");

  pq.fill_rgb(0, 0, 65535);

  hdr_vectorscope::PaneVectorscope blue;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, full_horizon(*pq.frame), ConversionFit::Stretch, pq.frame->width, pq.frame->height, blue);
  hdr_vectorscope::bt2020_rgb_unit_to_cb_cr(0.0F, 0.0F, 1.0F, cb, cr);

  const int bidx = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::quantize_cb_cr_axis_to_bin(cb), hdr_vectorscope::quantize_cb_cr_axis_to_bin(cr));
  check(blue.bins[static_cast<size_t>(bidx)] == blue.valid_total, "full blue bin");
  check(cb > 0.45F && cr < 0.0F, "full blue Cb/Cr signs");
}

size_t expected_bin(const int cb_bin, const int cr_bin) {
  return static_cast<size_t>(cb_bin + cr_bin * hdr_vectorscope::kGridSize);
}

void check_solid_pane(const hdr_vectorscope::PaneVectorscope& pane, const int cb_bin, const int cr_bin, const uint64_t count, const char* message) {
  const size_t bin = expected_bin(cb_bin, cr_bin);
  check(pane.status == hdr_vectorscope::PaneStatus::Ok && pane.valid_total == count && bin < pane.bins.size() && pane.bins[bin] == count, message);
}

void test_bt2111_main_bars() {
  // Independently calculated from the BT.2111-2 (2020) main R′G′B′ triplets and
  // BT.2100 Table 6 (Kr=.2627, Kb=.0593). Round coordinates to a 257-bin axis.
  struct ExpectedBar {
    const char* name;
    std::array<bool, 3> high;
    double cb_hlg, cr_hlg;
    int cb_bin_hlg, cr_bin_hlg;
    double cb_pq, cr_pq;
    int cb_bin_pq, cr_bin_pq;
  };

  constexpr ExpectedBar expected[] = {
      {"R", {true, false, false}, -.104722547, +.375000000, 101, 224, -.080939030, +.289833822, 107, 202},
      {"G", {false, true, false}, -.270277453, -.344839278, 59, 40, -.208894793, -.266522896, 75, 60},
      {"B", {false, false, true}, +.375000000, -.030160722, 224, 120, +.289833822, -.023310926, 202, 122},
      {"C", {false, true, true}, +.104722547, -.375000000, 155, 32, +.080939030, -.289833822, 149, 54},
      {"M", {true, false, true}, +.270277453, +.344839278, 197, 216, +.208894793, +.266522896, 181, 196},
      {"Y", {true, true, false}, -.375000000, +.030160722, 32, 136, -.289833822, +.023310926, 54, 134},
  };

  for (const bool hlg : {false, true}) {
    const auto& targets = hlg ? hdr_vectorscope::bt2111_chromatic_bar_targets_hlg() : hdr_vectorscope::bt2111_chromatic_bar_targets_pq();
    const uint16_t high_rgb48 = hlg ? 49151 : 37989;
    FrameHolder frame(4, 4, hlg ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084);

    for (size_t i = 0; i < targets.size(); ++i) {
      const auto& bar = expected[i];
      const auto& target = targets[i];
      const uint16_t r = bar.high[0] ? high_rgb48 : 0, g = bar.high[1] ? high_rgb48 : 0, b = bar.high[2] ? high_rgb48 : 0;

      const double cb = hlg ? bar.cb_hlg : bar.cb_pq, cr = hlg ? bar.cr_hlg : bar.cr_pq;
      const int cb_bin = hlg ? bar.cb_bin_hlg : bar.cb_bin_pq, cr_bin = hlg ? bar.cr_bin_hlg : bar.cr_bin_pq;
      const std::string label = std::string(hlg ? "BT.2111-2 HLG 75% " : "BT.2111-2 PQ 58% ") + bar.name;

      check(std::string(target.name) == bar.name && target.r == r && target.g == g && target.b == b, (label + " normalized RGB48").c_str());
      check(std::fabs(target.cb - cb) < 1e-6 && std::fabs(target.cr - cr) < 1e-6, (label + " chroma coordinates").c_str());

      frame.fill_rgb(r, g, b);

      hdr_vectorscope::PaneVectorscope pane;
      hdr_vectorscope::accumulate_pane_vectorscope_optimized(*frame.frame, full_horizon(*frame.frame), ConversionFit::Stretch, 4, 4, pane);
      check_solid_pane(pane, cb_bin, cr_bin, 16, (label + " native bin").c_str());
    }
  }
}

void test_pq_hlg_identical_bins_for_same_rgb() {
  FrameHolder pq(16, 16, AVCOL_TRC_SMPTE2084);
  pq.fill_rgb(50000, 30000, 10000);

  FrameHolder hlg(16, 16, AVCOL_TRC_ARIB_STD_B67);
  hlg.fill_rgb(50000, 30000, 10000);

  hdr_vectorscope::PaneVectorscope pq_pane;
  hdr_vectorscope::PaneVectorscope hlg_pane;
  const auto horizon = full_horizon(*pq.frame);

  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, horizon, ConversionFit::Stretch, pq.frame->width, pq.frame->height, pq_pane);
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*hlg.frame, horizon, ConversionFit::Stretch, hlg.frame->width, hlg.frame->height, hlg_pane);
  check(pq_pane.bins == hlg_pane.bins, "identical native RGB codes give identical PQ/HLG bins");
}

int reference_rgb48_bin(const uint16_t r, const uint16_t g, const uint16_t b) {
  // Independent BT.2100 reference with exact, nonnegative integer division.
  const int64_t y = 2627LL * r + 6780LL * g + 593LL * b;

  const auto rounded = [y](const uint16_t channel, const int64_t scale) {
    const int64_t d = scale * 65535;
    return (257 * d + 512 * (10000LL * channel - y)) / (2 * d);
  };

  return static_cast<int>(rounded(b, 18814) + 257 * rounded(r, 14746));
}

struct BoundaryPixel {
  std::array<uint16_t, 3> rgb;
  int cb;
  int cr;
};

// These are the closest possible rational distances to a rounding boundary,
// from below and above on each axis. The old GCC -Ofast float path put the
// first pixel into Cb 97 instead of 96.
constexpr std::array<BoundaryPixel, 4> kBoundaryPixels{{
    {{62235, 0, 1252}, 96, 249},
    {{58792, 45771, 0}, 32, 161},
    {{51028, 56883, 0}, 20, 125},
    {{57452, 61085, 0}, 11, 131},
}};

void test_exact_rgb48_boundaries() {
  for (const uint16_t r : {0, 65535}) {
    for (const uint16_t g : {0, 65535}) {
      for (const uint16_t b : {0, 65535}) {
        check(hdr_vectorscope::flat_index_from_rgb48(r, g, b) == reference_rgb48_bin(r, g, b), "RGB cube corner matches exact reference");
      }
    }
  }

  check(hdr_vectorscope::flat_index_from_rgb48(65535, 0, 0) == 92 + 257 * 256, "full red reaches positive Cr endpoint");
  check(hdr_vectorscope::flat_index_from_rgb48(0, 0, 65535) == 256 + 257 * 118, "full blue reaches positive Cb endpoint");

  for (const BoundaryPixel& pixel : kBoundaryPixels) {
    const auto& rgb = pixel.rgb;
    const int expected = pixel.cb + 257 * pixel.cr;

    check(reference_rgb48_bin(rgb[0], rgb[1], rgb[2]) == expected, "rational boundary fixture");
    check(hdr_vectorscope::flat_index_from_rgb48(rgb[0], rgb[1], rgb[2]) == expected, "RGB48 exact nearest boundary");
  }
}

void test_worker_identity() {
  constexpr int kWidth = 163;
  constexpr int kHeight = 47;
  constexpr int kContentWidth = 153;
  constexpr int kContentHeight = 38;

  // Requested ROI [-5,150) x [7,56) intersects the canvas and the centered
  // native content [5,158) x [4,42) in [5,150) x [7,42) (145 x 35).
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, -5, 7, 155, 49);

  for (const auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67}) {
    FrameHolder frame(kWidth, kHeight, trc);
    std::mt19937 random(0x485244);
    hdr_vectorscope::PaneVectorscope expected;

    for (int y = 0; y < kHeight; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);

      for (int i = 0; i < 3 * kWidth; ++i) {
        row[i] = static_cast<uint16_t>(random());
      }

      // Exercise each boundary case in the packed loop and rotate through
      // them in the last (scalar tail) pixel of successive rows.
      for (size_t i = 0; i < kBoundaryPixels.size(); ++i) {
        const auto& rgb = kBoundaryPixels[i].rgb;
        std::copy(rgb.begin(), rgb.end(), row + 3 * (5 + i));
      }

      const auto& tail_rgb = kBoundaryPixels[static_cast<size_t>(y) % kBoundaryPixels.size()].rgb;
      std::copy(tail_rgb.begin(), tail_rgb.end(), row + 3 * 149);

      if (y >= 7 && y < 42) {
        for (int x = 5; x < 150; ++x) {
          const uint16_t* pixel = row + 3 * x;
          ++expected.bins[static_cast<size_t>(reference_rgb48_bin(pixel[0], pixel[1], pixel[2]))];
          ++expected.valid_total;
        }
      }
    }

    check(expected.valid_total == 145 * 35, "clipped ROI reference pixel count");

    hdr_vectorscope::PaneVectorscope got;
    hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Native, kContentWidth, kContentHeight, got);
    check(pane_vectorscopes_equal(got, expected), "scalar clipped ROI matches exact RGB48 reference");

    for (int workers : {1, 2, 3, 4}) {
      hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*frame.frame, horizon, ConversionFit::Native, kContentWidth, kContentHeight, got, workers);
      check(dispatch_slots_are(workers == 1 ? 0 : workers), "clipped ROI uses requested worker count");

      if (!pane_vectorscopes_equal(got, expected)) {
        throw std::runtime_error("clipped ROI differs from exact RGB48 reference with " + std::to_string(workers) + " workers");
      }
    }
  }
}

void test_boundary_clamp() {
  check(hdr_vectorscope::quantize_cb_cr_axis_to_bin(-0.6F) == 0, "below axis clamps to 0");
  check(hdr_vectorscope::quantize_cb_cr_axis_to_bin(0.6F) == hdr_vectorscope::kGridSize - 1, "above axis clamps to max");
  check(hdr_vectorscope::quantize_cb_cr_axis_to_bin(0.0F) == hdr_vectorscope::kNeutralBin, "zero maps to neutral bin");
}

void test_high_collision_neutral() {
  FrameHolder pq(64, 64, AVCOL_TRC_SMPTE2084);
  pq.fill_rgb(30000, 30000, 30000);

  const auto one_row = hdr_luminance_waveform::shared_waveform_horizon(64, 64, -2, 63, 13, 3);
  const auto off_canvas = hdr_luminance_waveform::shared_waveform_horizon(64, 64, 64, 0, 3, 5);
  const auto full = full_horizon(*pq.frame);

  hdr_vectorscope::PaneVectorscope pane;
  const auto neutral = expected_bin(128, 128);

  for (int workers : {1, 2, 3, 4}) {
    // Alternate dense and sparse jobs to catch stale partials from slots that
    // do not run on the next job (e.g. there is only one intersecting row).
    for (const auto& fixture : {std::make_pair(full, 4096), std::make_pair(one_row, 11), std::make_pair(off_canvas, 0), std::make_pair(full, 4096)}) {
      hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*pq.frame, fixture.first, ConversionFit::Stretch, 64, 64, pane, workers);
      check(pane.valid_total == static_cast<uint64_t>(fixture.second), "collision job has exactly the valid pixels");

      for (size_t i = 0; i < pane.bins.size(); ++i) {
        check(pane.bins[i] == (i == neutral ? static_cast<uint64_t>(fixture.second) : 0), "collision bins must not leak between jobs");
      }
    }
  }
}

void test_shared_density_scale() {
  hdr_vectorscope::VectorscopeData data;
  data.left.status = hdr_vectorscope::PaneStatus::Ok;
  data.right.status = hdr_vectorscope::PaneStatus::Ok;
  data.left.bins[10] = 100;
  data.right.bins[20] = 400;
  data.left.valid_total = 100;
  data.right.valid_total = 400;

  check(hdr_vectorscope::shared_density_scale_max(data) == 400, "shared scale uses cross-pane peak");

  data.right.valid_total = 0;
  data.right.bins[20] = 0;
  check(hdr_vectorscope::shared_density_scale_max(data) == 100, "empty peer does not suppress valid pane scale");
}

void check_sdr_grid(const AVColorTransferCharacteristic trc, const AVColorPrimaries primaries, const AVColorSpace matrix) {
  // Odd width, padded rows and a cropped ROI. Exercise both sides of many
  // rounding boundaries, including very dark inputs and the SDR white limits.
  constexpr int w = 137, h = 131;
  FrameHolder frame(w, h, trc, primaries);
  frame.frame->colorspace = matrix;

  std::mt19937 random(0x534452);

  for (int y = 0; y < h; ++y) {
    auto* row = reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);

    for (int i = 0; i < w * 3; ++i) {
      row[i] = static_cast<uint16_t>(random()) >> (y % 4 == 0 ? 10 : 0);
    }

    std::fill_n(row + 3, 3, 0);
    std::fill_n(row + 6, 3, 65535);
  }

  for (const float white : {1.0F, 100.0F, 203.0F, 10000.0F}) {
    hdr_vectorscope::PaneVectorscope chroma, rgb;

    for (int y = 1; y < h - 1; ++y) {
      const auto* row = reinterpret_cast<const uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]);

      for (int x = 1; x < w - 1; ++x) {
        const auto* p = row + 3 * x;
        const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(p[0], p[1], p[2], trc, {white}, primaries);

        const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
        ++chroma.bins[reference_rgb48_bin(pq[0], pq[1], pq[2])];

        const auto bin = [](uint16_t code) { return std::lround(code * 256.0 / 65535.0); };

        ++rgb.bins[bin(pq[2]) + 257 * bin(pq[0])];
        ++chroma.valid_total;
        ++rgb.valid_total;
      }
    }

    hdr_vectorscope::VectorscopeData data;

    for (const auto mode : {ScopeColorMode::Yuv, ScopeColorMode::Rgb}) {
      hdr_vectorscope::compute_vectorscope_data(*frame.frame, *frame.frame, ConversionFit::Stretch, w, h, w, h, 1, 1, w - 2, h - 2, data, {{white}, {white}}, mode);

      const auto& expected = mode == ScopeColorMode::Rgb ? rgb : chroma;
      check(pane_vectorscopes_equal(data.left, expected) && pane_vectorscopes_equal(data.right, expected), "SDR lookup matches exact PQ RGB48 bins");
    }
  }
}

void test_sdr_derived_probes() {
  // Bin pairs independently calculated with D65 RGB→XYZ matrices from the H.273
  // primaries, the source transfer, ST 2084, and BT.2100 Table 6.
  struct Probe {
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
    AVColorSpace matrix;
    std::array<uint16_t, 3> rgb;
    const char* label;
    int cb_100, cr_100, cb_203, cr_203;
  };

  constexpr Probe probes[] = {
      {AVCOL_TRC_BT709, AVCOL_PRI_BT709, AVCOL_SPC_BT709, {32768, 12000, 3000}, "BT.709 SDR", 112, 143, 110, 144},
      {AVCOL_TRC_BT2020_10, AVCOL_PRI_BT2020, AVCOL_SPC_BT2020_NCL, {32768, 12000, 3000}, "BT.2020 SDR", 105, 152, 101, 154},
      {AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709, AVCOL_SPC_BT709, {32768, 12000, 3000}, "gamma 2.2", 112, 142, 110, 144},
      {AVCOL_TRC_LINEAR, AVCOL_PRI_BT2020, AVCOL_SPC_RGB, {8192, 32768, 61440}, "linear BT.2020", 140, 112, 141, 110},
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_SMPTE432, AVCOL_SPC_RGB, {65535, 0, 0}, "Display P3 red", 89, 161, 81, 164},
      // sRGB's full-range YCbCr JPEG matrix is not a BT.601 gamut.
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_BT709, AVCOL_SPC_BT470BG, {1024, 512, 0}, "sRGB", 123, 130, 122, 130},
      {AVCOL_TRC_BT709, AVCOL_PRI_BT470BG, AVCOL_SPC_BT470BG, {50000, 32768, 10000}, "BT.601 625-line SDR", 109, 137, 107, 137},
      {AVCOL_TRC_SMPTE170M, AVCOL_PRI_SMPTE170M, AVCOL_SPC_SMPTE170M, {28000, 9000, 50000}, "BT.601 525-line SDR", 153, 137, 155, 138},
      {AVCOL_TRC_GAMMA28, AVCOL_PRI_BT470BG, AVCOL_SPC_BT470BG, {50000, 32768, 10000}, "BT.601 625-line SDR (gamma 2.8)", 108, 138, 106, 139},
  };

  for (const auto& probe : probes) {
    check_sdr_grid(probe.trc, probe.primaries, probe.matrix);

    FrameHolder frame(8, 8, probe.trc, probe.primaries);
    frame.frame->colorspace = probe.matrix;
    frame.fill_rgb(probe.rgb[0], probe.rgb[1], probe.rgb[2]);

    const auto horizon = full_horizon(*frame.frame);

    for (const bool is_203 : {false, true}) {
      hdr_vectorscope::PaneVectorscope serial, parallel;
      const float white = is_203 ? 203.0F : 100.0F;
      const int cb = is_203 ? probe.cb_203 : probe.cb_100, cr = is_203 ? probe.cr_203 : probe.cr_100;

      hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, 8, 8, serial, white);
      hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*frame.frame, horizon, ConversionFit::Stretch, 8, 8, parallel, 3, white);

      check_solid_pane(serial, cb, cr, 64, probe.label);
      check(pane_vectorscopes_equal(serial, parallel), "SDR row workers match scalar bins");
      check(parallel.plot_transfer == hdr_vectorscope::PanePlotTransfer::SdrDerivedPq, "SDR qualification identifies derived PQ");
    }
  }
}

void test_sdr_mixed_panes_and_unavailable_peer() {
  FrameHolder sdr(8, 8, AVCOL_TRC_BT709, AVCOL_PRI_BT470BG);
  sdr.frame->colorspace = AVCOL_SPC_BT470BG;
  sdr.fill_rgb(50000, 32768, 10000);

  FrameHolder hlg(8, 8, AVCOL_TRC_ARIB_STD_B67);
  hlg.fill_rgb(49151, 0, 0);  // Main HLG red: bin (101, 224).

  hdr_vectorscope::VectorscopeData data;

  const auto compute = [&](const AVFrame& left, const AVFrame& right, const float white) { hdr_vectorscope::compute_vectorscope_data(left, right, ConversionFit::Stretch, 8, 8, 8, 8, 0, 0, 8, 8, data, {{white}, {white}}); };
  compute(*sdr.frame, *hlg.frame, 100.0F);

  check_solid_pane(data.left, 109, 137, 64, "BT.601 paired with native HLG");
  check_solid_pane(data.right, 101, 224, 64, "HLG remains signal-domain alongside derived SDR");

  compute(*hlg.frame, *sdr.frame, 100.0F);
  check_solid_pane(data.left, 101, 224, 64, "native HLG follows swapped input");
  check_solid_pane(data.right, 109, 137, 64, "derived SDR follows swapped input");

  compute(*hlg.frame, *sdr.frame, 203.0F);
  check_solid_pane(data.left, 101, 224, 64, "SDR white does not affect HLG");
  check_solid_pane(data.right, 107, 137, 64, "SDR white affects derived PQ bins");

  FrameHolder unsupported(8, 8, AVCOL_TRC_BT709, AVCOL_PRI_UNSPECIFIED);
  unsupported.frame->colorspace = AVCOL_SPC_SMPTE170M;  // A BT.601 matrix alone does not identify a gamut.
  unsupported.fill_rgb(65535, 0, 0);
  compute(*unsupported.frame, *sdr.frame, 203.0F);

  check(data.left.status == hdr_vectorscope::PaneStatus::Unavailable && data.left.valid_total == 0 && bins_sum_to_valid(data.left), "ambiguous BT.601 gamut is unavailable");
  check_solid_pane(data.right, 107, 137, 64, "unavailable peer leaves supported SDR untouched");
  check(hdr_vectorscope::shared_density_scale_max(data) == 64, "unavailable peer does not influence density scale");

  // A nonempty, known metadata combination also must satisfy native comparison rules.
  unsupported.frame->color_primaries = AVCOL_PRI_SMPTE170M;
  unsupported.frame->color_trc = AVCOL_TRC_IEC61966_2_1;

  compute(*sdr.frame, *unsupported.frame, 100.0F);
  check(data.right.status == hdr_vectorscope::PaneStatus::Unavailable && data.right.valid_total == 0 && bins_sum_to_valid(data.right), "sRGB with BT.601 primaries is unavailable");
  check_solid_pane(data.left, 109, 137, 64, "supported SDR is independent of mismatched peer metadata");
}

void test_scope_job_mask() {
  FrameHolder left(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder right(32, 32, AVCOL_TRC_ARIB_STD_B67);

  left.fill_rgb(40000, 40000, 40000);
  right.fill_rgb(20000, 50000, 30000);

  hdr_scope_job::NativeHdrWaveformJob job;
  job.output_mask = hdr_scope_job::kNativeHdrOutputVectorscope;

  job.roi_x = 0;
  job.roi_y = 0;
  job.roi_w = 32;
  job.roi_h = 32;
  job.fit = ConversionFit::Stretch;

  job.left_content_w = 32;
  job.left_content_h = 32;
  job.right_content_w = 32;
  job.right_content_h = 32;

  job.pane_width = 256;
  job.pane_height = 256;

  check(hdr_scope_job::fill_frame_refs(job, left.frame, right.frame), "fill_frame_refs");

  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);

  check(completed.vectorscope.ok, "vectorscope job ok");
  check(completed.vectorscope.vectorscope_data != nullptr, "vectorscope data valid");
  check(!completed.waveform.ok && !completed.histogram.ok, "F2-only skips F1/F3");
}

void test_all_scope_mask() {
  FrameHolder left(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder right(32, 32, AVCOL_TRC_SMPTE2084);

  left.fill_rgb(20000, 40000, 30000);
  right.fill_rgb(35000, 25000, 45000);

  hdr_scope_job::NativeHdrWaveformJob job;
  job.output_mask = hdr_scope_job::kNativeHdrOutputWaveform | hdr_scope_job::kNativeHdrOutputHistogram | hdr_scope_job::kNativeHdrOutputVectorscope;

  job.roi_x = 0;
  job.roi_y = 0;
  job.roi_w = 32;
  job.roi_h = 32;
  job.fit = ConversionFit::Stretch;

  job.left_content_w = 32;
  job.left_content_h = 32;
  job.right_content_w = 32;
  job.right_content_h = 32;

  job.pane_width = 128;
  job.pane_height = 128;

  check(hdr_scope_job::fill_frame_refs(job, left.frame, right.frame), "fill_frame_refs all scopes");

  hdr_scope_job::NativeHdrScopeCompleted completed;
  hdr_scope_job::compute_native_hdr_scope_job(job, completed);
  check(completed.waveform.ok && completed.histogram.ok && completed.vectorscope.ok, "F1+F2+F3 job completes");
}

void test_production_policy_at_cutoff() {
  hdr_color::ensure_pq_rgb48_lut_initialized();

  constexpr int kWidth = 512;
  constexpr int kHeight = 512;

  FrameHolder frame(kWidth, kHeight, AVCOL_TRC_SMPTE2084);
  fill_encoded_scene(frame, 3);

  const auto horizon = full_horizon(*frame.frame);
  hdr_vectorscope::PaneVectorscope scalar;
  hdr_vectorscope::PaneVectorscope policy;

  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*frame.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, scalar);
  hdr_vectorscope::accumulate_pane_vectorscope_optimized(*frame.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, policy);

  const int expect = production_dispatch_slots(kHeight, kWidth);
  check(pane_vectorscopes_equal(scalar, policy), "optimized matches scalar at 512x512");
  check(dispatch_slots_are(expect), "production policy dispatches at cutoff");
}

using BenchmarkClock = std::chrono::steady_clock;
constexpr int kBenchmarkWidth = 3840;
constexpr int kBenchmarkHeight = 2160;
constexpr size_t kNeutralFlatIndex = hdr_vectorscope::kNeutralBin * (hdr_vectorscope::kGridSize + 1);

struct BenchmarkCase {
  const char* label;
  AVColorTransferCharacteristic right_trc;
  AVColorPrimaries right_primaries;
  bool neutral;
};

constexpr BenchmarkCase kBenchmarkCases[]{
    {"PQ/SDR", AVCOL_TRC_BT709, AVCOL_PRI_BT709, false},
    {"PQ/HLG", AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020, false},
    {"PQ/PQ-neutral", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, true},
};

struct BenchmarkPair {
  FrameHolder left{kBenchmarkWidth, kBenchmarkHeight, AVCOL_TRC_SMPTE2084};
  FrameHolder right;

  explicit BenchmarkPair(const BenchmarkCase& fixture) : right(kBenchmarkWidth, kBenchmarkHeight, fixture.right_trc, fixture.right_primaries) {
    if (fixture.neutral) {
      left.fill_rgb(30000, 30000, 30000);
      right.fill_rgb(48000, 48000, 48000);
    } else {
      fill_encoded_scene(left, 1);
      fill_encoded_scene(right, 2);
    }
  }
};

void scan_benchmark_f2(const AVFrame& frame, const int force_workers, hdr_vectorscope::PaneVectorscope& out) {
  const auto horizon = full_horizon(frame);

  if (force_workers == 0) {
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(frame, horizon, ConversionFit::Stretch, frame.width, frame.height, out);
  } else {
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(frame, horizon, ConversionFit::Stretch, frame.width, frame.height, out, force_workers);
  }
}

void scan_benchmark_f2_pair(const BenchmarkPair& frames, const int force_workers, hdr_vectorscope::VectorscopeData& out) {
  scan_benchmark_f2(*frames.left.frame, force_workers, out.left);
  scan_benchmark_f2(*frames.right.frame, force_workers, out.right);
}

void reference_benchmark_bins(const AVFrame& frame, hdr_vectorscope::PaneVectorscope& out) {
  // Full-frame Stretch oracle: independent traversal and exact BT.2100 projection.
  const bool sdr = frame.color_trc == AVCOL_TRC_BT709;

  for (int y = 0; y < frame.height; ++y) {
    const auto* row = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(y) * frame.linesize[0]);

    for (int x = 0; x < frame.width; ++x) {
      const auto* pixel = row + 3 * x;
      std::array<uint16_t, 3> rgb{{pixel[0], pixel[1], pixel[2]}};

      if (sdr) {
        const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(rgb[0], rgb[1], rgb[2], frame.color_trc, {}, frame.color_primaries);
        rgb = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
      }

      ++out.bins[static_cast<size_t>(reference_rgb48_bin(rgb[0], rgb[1], rgb[2]))];
      ++out.valid_total;
    }
  }
}

struct BenchmarkVerification {
  int shipping_workers{0};
  uint64_t neutral_count_left{0};
  uint64_t neutral_count_right{0};
};

bool verify_benchmark_pair(const BenchmarkPair& frames, const bool neutral, const bool try_two_workers, BenchmarkVerification& verified) {
  const AVFrame* panes[]{frames.left.frame, frames.right.frame};

  for (int i = 0; i < 2; ++i) {
    hdr_vectorscope::PaneVectorscope expected;
    hdr_vectorscope::PaneVectorscope actual;

    reference_benchmark_bins(*panes[i], expected);

    if (neutral) {
      const uint64_t count = expected.bins[kNeutralFlatIndex];
      if (count != expected.valid_total) {
        return false;
      }

      (i == 0 ? verified.neutral_count_left : verified.neutral_count_right) = count;
    }

    // Test shipping first so that an optional two-worker check is only done if distinct.
    for (const int force_workers : {0, 1, 2}) {
      if (force_workers == 2 && (!try_two_workers || verified.shipping_workers <= 2)) {
        break;
      }

      scan_benchmark_f2(*panes[i], force_workers, actual);

      const auto& slots = hdr_vectorscope::last_vectorscope_dispatch_slots();
      const int workers = std::max(1, static_cast<int>(std::count(slots.begin(), slots.end(), 1)));

      if (force_workers == 0 && i == 0) {
        verified.shipping_workers = workers;
      }

      if (workers != (force_workers == 0 ? verified.shipping_workers : force_workers) || actual.status != hdr_vectorscope::PaneStatus::Ok || !pane_vectorscopes_equal(expected, actual)) {
        return false;
      }
    }
  }

  return true;
}

void print_benchmark_fixture(const BenchmarkCase& fixture, const BenchmarkVerification& verified) {
  std::cout << fixture.label << " bins_verified=true shipping_f2_workers=" << verified.shipping_workers;

  if (fixture.neutral) {
    std::cout << " neutral_flat_bin_index=" << kNeutralFlatIndex << " neutral_bin_count_left=" << verified.neutral_count_left << " neutral_bin_count_right=" << verified.neutral_count_right;
  }

  std::cout << std::endl;
}

int run_benchmark() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();

  constexpr int kTimed = 6;

  std::cout << "HDR vectorscope CPU benchmark (two 3840x2160 panes, full-frame ROI)\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";

  for (const auto& fixture : kBenchmarkCases) {
    const BenchmarkPair frames(fixture);
    BenchmarkVerification verified;

    if (!verify_benchmark_pair(frames, fixture.neutral, false, verified)) {
      return fail(std::string("before-timing benchmark equality failed for ") + fixture.label);
    }

    print_benchmark_fixture(fixture, verified);

    hdr_vectorscope::VectorscopeData out;
    scan_benchmark_f2_pair(frames, 1, out);
    scan_benchmark_f2_pair(frames, 0, out);

    std::array<std::vector<int64_t>, 2> samples;

    for (int repeat = 0; repeat < kTimed; ++repeat) {
      for (const int force_workers : {1 - repeat % 2, repeat % 2}) {
        const auto start = BenchmarkClock::now();

        scan_benchmark_f2_pair(frames, force_workers, out);
        samples[force_workers].push_back(std::chrono::duration_cast<std::chrono::microseconds>(BenchmarkClock::now() - start).count());
      }
    }

    const auto one_median = median_us(samples[1]);
    const auto shipping_median = median_us(samples[0]);

    std::cout << fixture.label << " one_f2_workers=1 one_median_us=" << one_median << " one_spread_us=" << spread_us(samples[1]) << " shipping_f2_workers=" << verified.shipping_workers << " shipping_median_us=" << shipping_median
              << " shipping_spread_us=" << spread_us(samples[0]) << " speedup_x=" << static_cast<double>(one_median) / shipping_median << std::endl;
  }

  return EXIT_SUCCESS;
}

constexpr auto kScopeInterval = std::chrono::milliseconds(250);
constexpr int kScopeIntervals = 8;

struct ContentionMode {
  const char* scopes;
  bool f1_f3;
  int force_f2_workers;  // -1 = F2 disabled, 0 = shipping worker policy.
};

struct ContentionWindow {
  size_t staging_pairs{0};
  int64_t staging_p95_us{0};
  int completed_scope_jobs{0};
  int64_t vectorscope_median_us{0};
  int64_t vectorscope_spread_us{0};
  bool scope_ok{true};
};

ContentionWindow measure_contention_window(const BenchmarkPair& frames, const ContentionMode& mode, RowWorkers& upload_pool, hdr_native_fp16_upload::StagingBuffer& staging, hdr_color::SdrUploadLut& sdr_lut) {
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.scrgb_content_white_nits = hdr_color::platform_scrgb_content_white_nits();
  ctx.sdr_lut = &sdr_lut;
  ctx.row_workers = &upload_pool;

  const SDL_Rect roi{0, 0, kBenchmarkWidth, kBenchmarkHeight};

  const auto stage_pair = [&]() {
    hdr_native_fp16_upload::stage_region(staging, roi.w, roi.h, *frames.left.frame, roi, false, ctx);
    hdr_native_fp16_upload::stage_region(staging, roi.w, roi.h, *frames.right.frame, roi, false, ctx);
  };

  stage_pair();

  ContentionWindow window;
  const bool with_f2 = mode.force_f2_workers >= 0;
  hdr_scope_job::NativeHdrWaveformJob scope_inputs;

  if (mode.f1_f3) {
    scope_inputs.roi_w = scope_inputs.left_content_w = scope_inputs.right_content_w = roi.w;
    scope_inputs.roi_h = scope_inputs.left_content_h = scope_inputs.right_content_h = roi.h;
    scope_inputs.fit = ConversionFit::Stretch;
    scope_inputs.pane_width = 512;
    scope_inputs.pane_height = 256;

    if (!hdr_scope_job::fill_frame_refs(scope_inputs, frames.left.frame, frames.right.frame)) {
      window.scope_ok = false;
      return window;
    }
  }

  std::vector<int64_t> pair_us;
  std::vector<int64_t> vectorscope_us;

  pair_us.reserve(2048);
  vectorscope_us.reserve(kScopeIntervals);

  BenchmarkClock::time_point begin;
  std::mutex start_mutex;
  std::condition_variable start_cv;

  bool scope_ready = false;
  bool started = false;
  std::thread scope_thread;

  if (mode.f1_f3 || with_f2) {
    scope_thread = std::thread([&]() {
      struct ReleasePools {
        ~ReleasePools() {
          hdr_vectorscope::release_vectorscope_row_workers();
          hdr_luminance_histogram::release_histogram_row_workers();
          hdr_luminance_waveform::release_waveform_row_workers();
        }
      } release_pools;

      const auto run_job = [&](int64_t& f2_us) {
        if (mode.f1_f3) {
          hdr_scope_job::NativeHdrWaveformResult waveform;
          hdr_scope_job::NativeHdrHistogramResult histogram;

          if (!hdr_scope_job::rasterize_native_hdr_waveform(scope_inputs, waveform) || !hdr_scope_job::rasterize_native_hdr_histogram(scope_inputs, histogram)) {
            return false;
          }
        }

        if (with_f2) {
          hdr_vectorscope::VectorscopeData data;
          const auto start = BenchmarkClock::now();

          scan_benchmark_f2_pair(frames, mode.force_f2_workers, data);
          f2_us = std::chrono::duration_cast<std::chrono::microseconds>(BenchmarkClock::now() - start).count();

          return data.left.valid_total > 0 && data.right.valid_total > 0;
        }

        return true;
      };

      int64_t f2_us = 0;
      window.scope_ok = run_job(f2_us);  // Warm this thread's scope pools before starting the clock.

      {
        std::unique_lock<std::mutex> lock(start_mutex);

        scope_ready = true;
        start_cv.notify_one();
        start_cv.wait(lock, [&]() { return started; });
      }

      const auto deadline = begin + kScopeIntervals * kScopeInterval;

      for (auto next = begin; window.scope_ok && next < deadline;) {
        std::this_thread::sleep_until(next);

        const auto now = BenchmarkClock::now();
        if (now >= deadline) {
          break;
        }

        // Consume the newest due tick, not all the stale ticks accumulated during a slow job.
        next += (1 + (now - next) / kScopeInterval) * kScopeInterval;
        window.scope_ok = run_job(f2_us);

        if (window.scope_ok && BenchmarkClock::now() <= deadline) {
          ++window.completed_scope_jobs;

          if (with_f2) {
            vectorscope_us.push_back(f2_us);
          }
        }
      }
    });
  }

  {
    std::unique_lock<std::mutex> lock(start_mutex);

    if (scope_thread.joinable()) {
      start_cv.wait(lock, [&]() { return scope_ready; });
    }

    begin = BenchmarkClock::now();
    started = true;

    start_cv.notify_one();
  }

  const auto deadline = begin + kScopeIntervals * kScopeInterval;

  for (auto start = BenchmarkClock::now(); start < deadline; start = BenchmarkClock::now()) {
    stage_pair();

    const auto end = BenchmarkClock::now();

    if (end <= deadline) {
      pair_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
    }
  }

  if (scope_thread.joinable()) {
    scope_thread.join();
  }

  window.staging_pairs = pair_us.size();
  window.staging_p95_us = percentile_us(pair_us, 0.95);
  window.vectorscope_median_us = median_us(vectorscope_us);
  window.vectorscope_spread_us = spread_us(vectorscope_us);

  return window;
}

int run_contention() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();

  const char* two_workers = std::getenv("HDR_VECTORSCOPE_BENCH_TWO_WORKERS");
  const bool try_two_workers = two_workers != nullptr && std::string(two_workers) == "1";

  constexpr int kRepeats = 2;

  constexpr auto kWindowMs = (kScopeIntervals * kScopeInterval).count();
  RowWorkers upload_pool;
  hdr_color::SdrUploadLut sdr_lut;
  hdr_native_fp16_upload::StagingBuffer staging;

  std::cout << "HDR vectorscope playback contention (two 3840x2160 panes)\n";
  std::cout << "interval_ms=" << kScopeInterval.count() << " window_ms=" << kWindowMs << " repeats=" << kRepeats << " order=forward,reverse\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << " staging_workers=" << upload_pool.size() << "\n";

  for (const auto& fixture : kBenchmarkCases) {
    const BenchmarkPair frames(fixture);
    BenchmarkVerification verified;

    if (!verify_benchmark_pair(frames, fixture.neutral, try_two_workers, verified)) {
      return fail(std::string("before-timing contention equality failed for ") + fixture.label);
    }

    print_benchmark_fixture(fixture, verified);

    std::vector<ContentionMode> modes{
        {"none", false, -1},
        {"F2", false, 1},
        {"F2", false, 0},
        {"F1+F3", true, -1},
        {"F1+F2+F3", true, 1},
        {"F1+F2+F3", true, 0},
    };

    if (try_two_workers && verified.shipping_workers > 2) {
      modes.push_back({"F2", false, 2});
      modes.push_back({"F1+F2+F3", true, 2});
    }

    for (int repeat = 1; repeat <= kRepeats; ++repeat) {
      for (const auto& mode : modes) {
        const ContentionWindow window = measure_contention_window(frames, mode, upload_pool, staging, sdr_lut);
        if (!window.scope_ok || window.staging_pairs == 0) {
          return fail(std::string("invalid contention window for ") + fixture.label + " " + mode.scopes);
        }

        const int effective_workers = mode.force_f2_workers == 0 ? verified.shipping_workers : std::max(0, mode.force_f2_workers);
        const char* f2_policy = mode.force_f2_workers < 0 ? "off" : mode.force_f2_workers == 0 ? "shipping" : mode.force_f2_workers == 1 ? "one" : "two";

        std::cout << fixture.label << " " << mode.scopes << " repeat=" << repeat << " f2_policy=" << f2_policy << " f2_workers=" << effective_workers << " staging_pairs=" << window.staging_pairs
                  << " pairs_per_s=" << window.staging_pairs * 1000.0 / kWindowMs << " staging_p95_us=" << window.staging_p95_us << " completed_scope_jobs=" << window.completed_scope_jobs << " intervals=" << kScopeIntervals
                  << " completed_jobs_per_interval=" << static_cast<double>(window.completed_scope_jobs) / kScopeIntervals;

        if (mode.force_f2_workers >= 0 && window.completed_scope_jobs > 0) {
          std::cout << " f2_median_us=" << window.vectorscope_median_us << " f2_spread_us=" << window.vectorscope_spread_us;
        }

        std::cout << std::endl;
      }

      std::reverse(modes.begin(), modes.end());
    }
  }

  return EXIT_SUCCESS;
}

int run_tests() {
  test_neutral_centers();
  test_rgb_endpoints();
  test_bt2111_main_bars();
  test_pq_hlg_identical_bins_for_same_rgb();
  test_exact_rgb48_boundaries();

  test_worker_identity();
  test_boundary_clamp();
  test_high_collision_neutral();
  test_shared_density_scale();

  test_sdr_derived_probes();
  test_sdr_mixed_panes_and_unavailable_peer();

  test_scope_job_mask();
  test_all_scope_mask();
  test_production_policy_at_cutoff();

  return EXIT_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
  struct ReleaseWorkers {
    ~ReleaseWorkers() {
      hdr_vectorscope::release_vectorscope_row_workers();
      hdr_luminance_histogram::release_histogram_row_workers();
    }
  } release_workers;

  if (argc > 1 && std::string(argv[1]) == "--benchmark") {
    return run_benchmark();
  }

  if (argc > 1 && std::string(argv[1]) == "--contention") {
    return run_contention();
  }

  try {
    const int rc = run_tests();

    if (rc == EXIT_SUCCESS) {
      std::cout << "test_hdr_vectorscope: OK\n";
    }

    return rc;
  } catch (const std::exception& e) {
    return fail(e.what());
  }
}
