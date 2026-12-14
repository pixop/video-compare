#include "hdr_color.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_waveform.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_vectorscope.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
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

void test_bt2111_bars_match_projection() {
  const auto& bars = hdr_vectorscope::bt2111_chromatic_bar_targets_pq();
  for (const auto& bar : bars) {
    const int idx = hdr_vectorscope::flat_index_from_rgb48(bar.r, bar.g, bar.b);
    const int expected = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::quantize_cb_cr_axis_to_bin(bar.cb), hdr_vectorscope::quantize_cb_cr_axis_to_bin(bar.cr));
    if (idx != expected) {
      throw std::runtime_error(std::string("BT.2111 bar ") + bar.name);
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

void test_worker_identity() {
  FrameHolder pq(97, 53, AVCOL_TRC_SMPTE2084);
  for (int y = 0; y < pq.frame->height; ++y) {
    uint16_t* row = reinterpret_cast<uint16_t*>(pq.frame->data[0] + y * pq.frame->linesize[0]);
    for (int x = 0; x < pq.frame->width; ++x) {
      row[x * 3 + 0] = static_cast<uint16_t>((x * 701 + y * 997) % 65536);
      row[x * 3 + 1] = static_cast<uint16_t>((x * 409 + y * 311) % 65536);
      row[x * 3 + 2] = static_cast<uint16_t>((x * 173 + y * 821) % 65536);
    }
  }
  const auto horizon = full_horizon(*pq.frame);
  hdr_vectorscope::PaneVectorscope ref;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*pq.frame, horizon, ConversionFit::Stretch, pq.frame->width, pq.frame->height, ref);
  for (int workers : {1, 2, 3, 4}) {
    hdr_vectorscope::PaneVectorscope got;
    hdr_vectorscope::accumulate_pane_vectorscope_with_row_workers(*pq.frame, horizon, ConversionFit::Stretch, pq.frame->width, pq.frame->height, got, workers);
    check(got.bins == ref.bins, "worker bins match scalar reference");
    check(got.valid_total == ref.valid_total, "worker valid_total matches scalar reference");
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
  const auto horizon = full_horizon(*pq.frame);
  hdr_vectorscope::PaneVectorscope pane;
  hdr_vectorscope::accumulate_pane_vectorscope_optimized(*pq.frame, horizon, ConversionFit::Stretch, pq.frame->width, pq.frame->height, pane);
  const int neutral = hdr_vectorscope::kNeutralBin + hdr_vectorscope::kNeutralBin * hdr_vectorscope::kGridSize;
  uint64_t non_neutral = 0;
  for (size_t i = 0; i < pane.bins.size(); ++i) {
    if (static_cast<int>(i) != neutral) {
      non_neutral += pane.bins[i];
    }
  }
  check(non_neutral == 0, "neutral collision frame uses one bin");
  check(pane.bins[static_cast<size_t>(neutral)] == pane.valid_total, "collision bin holds all samples");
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

void test_sdr_derived_not_raw() {
  FrameHolder sdr(8, 8, AVCOL_TRC_BT709, AVCOL_PRI_BT709);
  sdr.fill_rgb(65535, 0, 0);
  hdr_vectorscope::PaneVectorscope derived;
  hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*sdr.frame, full_horizon(*sdr.frame), ConversionFit::Stretch, sdr.frame->width, sdr.frame->height, derived);
  check(derived.plot_transfer == hdr_vectorscope::PanePlotTransfer::SdrDerivedPq, "SDR pane uses derived PQ path");
  const int raw_idx = hdr_vectorscope::flat_index_from_rgb48(65535, 0, 0);
  check(derived.bins[static_cast<size_t>(raw_idx)] != derived.valid_total, "SDR does not plot raw BT.709 codes as BT.2020");
}

void test_bt601_unavailable() {
  FrameHolder pane(4, 4, AVCOL_TRC_BT709, AVCOL_PRI_BT470BG);
  hdr_vectorscope::PaneVectorscope qual;
  hdr_vectorscope::qualify_pane(*pane.frame, qual);
  check(qual.status == hdr_vectorscope::PaneStatus::Unavailable, "BT.601 unavailable");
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
  check(completed.vectorscope.vectorscope_data_valid, "vectorscope data valid");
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

int run_benchmark() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();
  struct Case {
    const char* label;
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
  };
  const Case cases[]{{"PQ", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020}, {"HLG", AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020}, {"SDR", AVCOL_TRC_BT709, AVCOL_PRI_BT709}};
  const int sizes[][2]{{1920, 1080}, {3840, 2160}};
  constexpr int kWarmup = 2;
  constexpr int kTimed = 5;
  std::cout << "HDR vectorscope CPU benchmark (both panes, full-frame ROI)\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";
  std::cout << "baseline=accumulate_pane_vectorscope_scalar_baseline candidate=accumulate_pane_vectorscope_optimized\n";
  for (const auto& size : sizes) {
    for (const auto& c : cases) {
      FrameHolder left(size[0], size[1], c.trc, c.primaries);
      FrameHolder right(size[0], size[1], c.trc, c.primaries);
      fill_encoded_scene(left, 1);
      fill_encoded_scene(right, 2);
      const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(size[0], size[1], 0, 0, size[0], size[1]);
      hdr_vectorscope::PaneVectorscope base_left;
      hdr_vectorscope::PaneVectorscope base_right;
      hdr_vectorscope::PaneVectorscope cand_left;
      hdr_vectorscope::PaneVectorscope cand_right;
      const float sdr_white = hdr_color::kDefaultSdrWhiteNits;
      for (int i = 0; i < kWarmup; ++i) {
        hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], base_left, sdr_white);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], cand_right, sdr_white);
      }
      std::vector<int64_t> base_us;
      std::vector<int64_t> cand_us;
      for (int i = 0; i < kTimed; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], base_left, sdr_white);
        hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], base_right, sdr_white);
        base_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        const auto u0 = std::chrono::steady_clock::now();
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, size[0], size[1], cand_left, sdr_white);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, size[0], size[1], cand_right, sdr_white);
        cand_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - u0).count());
      }
      if (!pane_vectorscopes_equal(base_left, cand_left) || !pane_vectorscopes_equal(base_right, cand_right) || base_left.valid_total == 0) {
        return fail("benchmark paths disagree on bins");
      }
      const int64_t base_median = median_us(base_us);
      const int64_t cand_median = median_us(cand_us);
      std::cout << size[0] << "x" << size[1] << " " << c.label << " serial_median_us=" << base_median << " serial_spread_us=" << spread_us(base_us) << " parallel_median_us=" << cand_median
                << " parallel_spread_us=" << spread_us(cand_us) << " speedup_x=";
      if (cand_median > 0) {
        std::cout << (static_cast<double>(base_median) / static_cast<double>(cand_median));
      } else {
        std::cout << "n/a";
      }
      std::cout << "\n";
    }
  }
  FrameHolder neutral(3840, 2160, AVCOL_TRC_SMPTE2084);
  neutral.fill_rgb(30000, 30000, 30000);
  const auto neutral_horizon = full_horizon(*neutral.frame);
  hdr_vectorscope::PaneVectorscope serial_neutral;
  hdr_vectorscope::PaneVectorscope parallel_neutral;
  std::vector<int64_t> serial_us;
  std::vector<int64_t> parallel_us;
  for (int i = 0; i < kWarmup + kTimed; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*neutral.frame, neutral_horizon, ConversionFit::Stretch, 3840, 2160, serial_neutral);
    if (i >= kWarmup) {
      serial_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    }
    const auto u0 = std::chrono::steady_clock::now();
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(*neutral.frame, neutral_horizon, ConversionFit::Stretch, 3840, 2160, parallel_neutral);
    if (i >= kWarmup) {
      parallel_us.push_back(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - u0).count());
    }
  }
  const int neutral_idx = hdr_vectorscope::kNeutralBin + hdr_vectorscope::kNeutralBin * hdr_vectorscope::kGridSize;
  if (serial_neutral.bins[static_cast<size_t>(neutral_idx)] != serial_neutral.valid_total || !pane_vectorscopes_equal(serial_neutral, parallel_neutral)) {
    return fail("neutral collision benchmark mismatch");
  }
  std::cout << "3840x2160 PQ neutral_collision serial_median_us=" << median_us(serial_us) << " parallel_median_us=" << median_us(parallel_us) << " single_bin=" << neutral_idx << "\n";
  return EXIT_SUCCESS;
}

struct ContentionWindow {
  int64_t elapsed_us{0};
  int64_t staging_pairs{0};
  int64_t staging_p95_us{0};
  int scope_jobs{0};
  int64_t vectorscope_median_us{0};
  int64_t vectorscope_spread_us{0};
};

ContentionWindow measure_contention_window(FrameHolder& left, FrameHolder& right, const AVColorTransferCharacteristic trc, const bool serial, const bool with_vectorscope, const bool with_histogram,
                                           const bool with_waveform, RowWorkers& upload_pool, hdr_native_fp16_upload::StagingBuffer& staging, hdr_color::SdrUploadLut& sdr_lut) {
  constexpr int kWidth = 3840;
  constexpr int kHeight = 2160;
  constexpr int kPaneW = 512;
  constexpr int kPaneH = 256;
  constexpr int kWindowMs = 3000;
  constexpr int64_t kIntervalUs = 250000;
  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.scrgb_content_white_nits = hdr_color::platform_scrgb_content_white_nits();
  ctx.sdr_white_nits = hdr_color::kDefaultSdrWhiteNits;
  ctx.sdr_lut = &sdr_lut;
  ctx.row_workers = &upload_pool;
  const SDL_Rect roi{0, 0, kWidth, kHeight};
  std::atomic<uint64_t> sink{0};
  struct StageSample {
    int64_t elapsed_us{0};
    std::chrono::steady_clock::time_point begin{};
    std::chrono::steady_clock::time_point end{};
  };
  const auto stage_pair = [&]() {
    StageSample sample;
    sample.begin = std::chrono::steady_clock::now();
    const auto left_view = hdr_native_fp16_upload::stage_region(staging, kWidth, kHeight, *left.frame, roi, false, ctx);
    const auto right_view = hdr_native_fp16_upload::stage_region(staging, kWidth, kHeight, *right.frame, roi, false, ctx);
    if (left_view.upload_pixels != nullptr) {
      sink.fetch_add(left_view.upload_pixels[0], std::memory_order_relaxed);
    }
    if (right_view.upload_pixels != nullptr) {
      sink.fetch_add(right_view.upload_pixels[0], std::memory_order_relaxed);
    }
    sample.end = std::chrono::steady_clock::now();
    sample.elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(sample.end - sample.begin).count();
    return sample;
  };
  const auto scope_job = [&](int64_t& vectorscope_us) {
    std::vector<uint8_t> rgb;
    hdr_luminance_waveform::HstackLayout layout;
    std::string title;
    if (with_waveform) {
      hdr_luminance_waveform::build_hstack_waveform_bitmap(*left.frame, *right.frame, ConversionFit::Stretch, kWidth, kHeight, kWidth, kHeight, 0, 0, kWidth, kHeight, kPaneW, kPaneH, rgb, layout, title);
      if (!rgb.empty()) {
        sink.fetch_add(rgb.back(), std::memory_order_relaxed);
      }
    }
    if (with_histogram) {
      hdr_luminance_histogram::PaneHistogram ha;
      hdr_luminance_histogram::PaneHistogram hb;
      if (serial) {
        hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, ha);
        hdr_luminance_histogram::accumulate_pane_histogram_serial_row_scan(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, hb);
      } else {
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, ha);
        hdr_luminance_histogram::accumulate_pane_histogram_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, trc, hb);
      }
      sink.fetch_add(ha.valid_total + hb.valid_total, std::memory_order_relaxed);
    }
    if (with_vectorscope) {
      hdr_vectorscope::PaneVectorscope va;
      hdr_vectorscope::PaneVectorscope vb;
      const auto t0 = std::chrono::steady_clock::now();
      if (serial) {
        hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, va);
        hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, vb);
      } else {
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, va);
        hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, vb);
      }
      vectorscope_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
      sink.fetch_add(va.valid_total + vb.valid_total, std::memory_order_relaxed);
    }
  };
  stage_pair();
  int64_t warmup_us = 0;
  scope_job(warmup_us);
  std::atomic<bool> run{true};
  std::vector<int64_t> pair_us;
  std::vector<int64_t> vectorscope_us;
  std::chrono::steady_clock::time_point staging_begin{};
  std::chrono::steady_clock::time_point staging_end{};
  std::thread staging_thread([&]() {
    while (run.load(std::memory_order_relaxed)) {
      const StageSample sample = stage_pair();
      if (pair_us.empty()) {
        staging_begin = sample.begin;
      }
      staging_end = sample.end;
      pair_us.push_back(sample.elapsed_us);
    }
  });
  std::thread scope_thread([&]() {
    struct ReleasePools {
      ~ReleasePools() {
        hdr_vectorscope::release_vectorscope_row_workers();
        hdr_luminance_histogram::release_histogram_row_workers();
        hdr_luminance_waveform::release_waveform_row_workers();
      }
    } release_pools;
    auto next = std::chrono::steady_clock::now();
    while (run.load(std::memory_order_relaxed)) {
      const auto now = std::chrono::steady_clock::now();
      if (now < next) {
        std::this_thread::sleep_until(next);
      }
      if (!run.load(std::memory_order_relaxed)) {
        break;
      }
      next += std::chrono::microseconds(kIntervalUs);
      int64_t sample = 0;
      scope_job(sample);
      vectorscope_us.push_back(sample);
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(kWindowMs));
  run.store(false, std::memory_order_relaxed);
  staging_thread.join();
  scope_thread.join();
  ContentionWindow window;
  if (!pair_us.empty()) {
    window.elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(staging_end - staging_begin).count();
  }
  window.staging_pairs = static_cast<int64_t>(pair_us.size());
  window.staging_p95_us = percentile_us(pair_us, 0.95);
  window.scope_jobs = static_cast<int>(vectorscope_us.size());
  window.vectorscope_median_us = median_us(vectorscope_us);
  window.vectorscope_spread_us = spread_us(vectorscope_us);
  (void)sink;
  return window;
}

int run_contention() {
  hdr_color::ensure_pq_rgb48_lut_initialized();
  hdr_color::ensure_hlg_rgb48_lut_initialized();
  constexpr int kWidth = 3840;
  constexpr int kHeight = 2160;
  struct Case {
    const char* label;
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
  };
  const Case cases[]{{"PQ", AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020}, {"HLG", AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020}, {"SDR", AVCOL_TRC_BT709, AVCOL_PRI_BT709}};
  const struct Mode {
    const char* label;
    bool vectorscope;
    bool histogram;
    bool waveform;
  } modes[]{{"F2", true, false, false}, {"F1+F3", false, true, true}, {"F2+F1+F3", true, true, true}};
  RowWorkers upload_pool;
  hdr_color::SdrUploadLut sdr_lut;
  std::cout << "HDR vectorscope playback contention (two 3840x2160 panes)\n";
  std::cout << "scope interval 250 ms, window 3000 ms, repeats=2 alternating serial then parallel\n";
  std::cout << "compiler=" << __VERSION__ << " hc=" << std::thread::hardware_concurrency() << "\n";
  for (const auto& c : cases) {
    FrameHolder left(kWidth, kHeight, c.trc, c.primaries);
    FrameHolder right(kWidth, kHeight, c.trc, c.primaries);
    fill_encoded_scene(left, 1);
    fill_encoded_scene(right, 2);
    sdr_lut.select(c.trc, c.primaries, hdr_color::platform_scrgb_content_white_nits(), hdr_color::kDefaultSdrWhiteNits);
    const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kWidth, kHeight, 0, 0, kWidth, kHeight);
    hdr_vectorscope::PaneVectorscope serial_left;
    hdr_vectorscope::PaneVectorscope serial_right;
    hdr_vectorscope::PaneVectorscope parallel_left;
    hdr_vectorscope::PaneVectorscope parallel_right;
    hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, serial_left);
    hdr_vectorscope::accumulate_pane_vectorscope_scalar_baseline(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, serial_right);
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(*left.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, parallel_left);
    hdr_vectorscope::accumulate_pane_vectorscope_optimized(*right.frame, horizon, ConversionFit::Stretch, kWidth, kHeight, parallel_right);
    if (!pane_vectorscopes_equal(serial_left, parallel_left) || !pane_vectorscopes_equal(serial_right, parallel_right)) {
      return fail(std::string("contention paths disagree before timing for ") + c.label);
    }
    hdr_native_fp16_upload::StagingBuffer staging;
    for (const auto& mode : modes) {
      for (int repeat = 0; repeat < 2; ++repeat) {
        for (const bool serial : {true, false}) {
          const ContentionWindow window = measure_contention_window(left, right, c.trc, serial, mode.vectorscope, mode.histogram, mode.waveform, upload_pool, staging, sdr_lut);
          const double seconds = static_cast<double>(window.elapsed_us) / 1000000.0;
          const double pairs_per_s = seconds > 0.0 ? static_cast<double>(window.staging_pairs) / seconds : 0.0;
          std::cout << c.label << " " << mode.label << " repeat=" << repeat << " vectorscope=" << (serial ? "serial" : "parallel") << " elapsed_us=" << window.elapsed_us
                    << " staging_pairs=" << window.staging_pairs << " pairs_per_s=" << pairs_per_s << " staging_p95_us=" << window.staging_p95_us << " scope_jobs=" << window.scope_jobs
                    << " vectorscope_median_us=" << window.vectorscope_median_us << " vectorscope_spread_us=" << window.vectorscope_spread_us << "\n";
        }
      }
    }
  }
  return EXIT_SUCCESS;
}

int run_tests() {
  test_neutral_centers();
  test_rgb_endpoints();
  test_bt2111_bars_match_projection();
  test_pq_hlg_identical_bins_for_same_rgb();
  test_worker_identity();
  test_boundary_clamp();
  test_high_collision_neutral();
  test_shared_density_scale();
  test_sdr_derived_not_raw();
  test_bt601_unavailable();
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