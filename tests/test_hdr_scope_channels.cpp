#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include "hdr_scope_channels.h"

namespace {
using namespace hdr_scope_job;
using namespace hdr_luminance_histogram;
using namespace hdr_luminance_waveform;
using Mode = ScopeColorMode;
using hdr_scope::DisplayMode;
using Pixel = std::array<uint16_t, 3>;
constexpr Pixel red{{65535, 0, 0}}, blue{{0, 0, 65535}}, gray{{32768, 32768, 32768}};

void check(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void fill(AVFrame& frame, Pixel pixel) {
  for (int y = 0; y < frame.height; ++y) {
    auto* row = reinterpret_cast<uint16_t*>(frame.data[0] + y * frame.linesize[0]);

    for (int x = 0; x < frame.width; ++x) {
      std::copy(pixel.begin(), pixel.end(), row + 3 * x);
    }
  }
}

NativeHdrWaveformJob fixture(int w, int h, Mode mode) {
  NativeHdrWaveformJob job;
  job.epoch = 9;
  job.submit_seq = 7;
  job.output_mask = kNativeHdrOutputHistogram | kNativeHdrOutputWaveform | kNativeHdrOutputVectorscope;
  job.options.color_modes = {mode, mode, mode};

  job.pane_width = 300;
  job.pane_height = 257;
  job.roi_w = w;
  job.roi_h = h;

  for (auto* ref : {&job.left, &job.right}) {
    ref->frame = av_frame_alloc();

    auto& frame = *ref->frame;
    frame.format = AV_PIX_FMT_RGB48LE;
    frame.width = w;
    frame.height = h;

    frame.color_primaries = AVCOL_PRI_BT2020;
    frame.color_trc = AVCOL_TRC_SMPTE2084;
    frame.colorspace = AVCOL_SPC_BT2020_NCL;
    frame.color_range = AVCOL_RANGE_JPEG;

    check(av_frame_get_buffer(&frame, 0) == 0, "allocate fixture");

    fill(frame, ref == &job.left ? red : blue);
  }

  return job;
}

void check_spike(const PaneHistogram& data, int bin, uint64_t count) {
  check(data.valid_total == count && data.bins[bin] == count && data.above_range == 0, "wrong channel histogram peak");
  check(std::accumulate(data.bins.begin(), data.bins.end(), uint64_t{0}) == count, "incorrect bin total");
}

void test_rgb() {
  auto job = fixture(100, 8, Mode::Rgb);
  NativeHdrScopeCompleted result;

  compute_native_hdr_scope_job(job, result);

  const auto& hist = result.histogram;
  const auto& wave = result.waveform;

  check(hist.ok && hist.histograms.size() == 3 && hist.percent_axis_ceiling == 100 && hist.epoch == job.epoch, "RGB histogram payload");
  check(wave.ok && wave.channels.count() == 3 && wave.submit_seq == job.submit_seq, "RGB waveform payload");

  for (int c = 0; c < 3; ++c) {
    check_spike(hist.histograms[c].left, c == 0 ? 255 : 0, 800);
    check_spike(hist.histograms[c].right, c == 2 ? 255 : 0, 800);
    check(wave.stats[0].peak_rows[c * 100] == (c == 0 ? 0 : 256), "red parade channel order");
    check(wave.stats[1].peak_rows[c * 100] == (c == 2 ? 0 : 256), "blue parade channel order");
  }

  const auto& grid = *result.vectorscope.vectorscope_data;
  check(grid.rgb_axes && grid.left.bins[256 * 257] == 800 && grid.right.bins[256] == 800, "B/R vectorscope endpoints");

  // HLG with a saturated red input has a lower OOTF gain than neutral white.
  job.right.frame->color_trc = AVCOL_TRC_ARIB_STD_B67;
  fill(*job.right.frame, red);
  job.options.histogram.max_nits = 1000;
  job.options.waveform.max_nits = 400;
  job.options.waveform.intensity = 0;

  compute_native_hdr_scope_job(job, result);

  const float hlg_red = 1000 * std::pow(0.2627, 0.2);
  check(std::abs(wave.stats[1].peak_nits - hlg_red) < 0.01F, "HLG shared OOTF");
  check_spike(hist.histograms[0].right, bin_index_for_display_nits(hlg_red), 800);
  check(hist.histograms[0].left.above_range == 800 && hist.histograms[1].left.above_range == 0, "independent channel overflows");
  check(wave.stats[1].peak_rows[0] == kPeakAboveRange && wave.stats[1].peak_rows[100] == kNoPeak, "muted waveform keeps only over-range markers");
}

void test_wide_sdr() {
  auto job = fixture(100, 8, Mode::Rgb);
  auto& p3 = *job.left.frame;
  p3.color_primaries = AVCOL_PRI_SMPTE432;
  p3.color_trc = AVCOL_TRC_IEC61966_2_1;
  p3.colorspace = AVCOL_SPC_RGB;

  job.right.frame->color_trc = AVCOL_TRC_BT2020_12;
  job.levels.right.sdr_white_nits = 203;

  NativeHdrScopeCompleted result;
  compute_native_hdr_scope_job(job, result);

  // Saturated P3 red has a negative BT.2020 blue component. The RGB plots
  // have a zero floor, and a column at the floor still contains a sample.
  const auto& hist = result.histogram.histograms;
  check_spike(hist[0].left, bin_index_for_display_nits(75.3833F), 800);
  check_spike(hist[1].left, bin_index_for_display_nits(4.57438F), 800);
  check_spike(hist[2].left, 0, 800);
  check(result.waveform.stats[0].peak_rows[200] == 256, "P3 red has a blue trace at zero");
  check_spike(hist[2].right, bin_index_for_display_nits(203), 800);

  job.options.color_modes = {Mode::Luminance, Mode::Yuv, Mode::Luminance};
  compute_native_hdr_scope_job(job, result);

  check(std::abs(result.waveform.stats[0].peak_nits - 22.89745F) < 0.001F, "P3 luminance uses signed BT.2020 channels");
  check(std::abs(result.waveform.stats[1].peak_nits - 203 * 0.0593F) < 0.001F, "BT.2020 SDR blue luminance");
}

void test_hlg_peak() {
  auto job = fixture(100, 8, Mode::Luminance);
  job.right.frame->color_trc = AVCOL_TRC_ARIB_STD_B67;

  fill(*job.right.frame, {{49151, 0, 0}});

  NativeHdrScopeCompleted result;
  compute_native_hdr_scope_job(job, result);

  const auto signal = result.vectorscope.vectorscope_data->right.bins;
  const auto pq = result.histogram.histograms.front().left.bins;

  job.levels.right.hlg = hdr_color::HlgReference(600);
  compute_native_hdr_scope_job(job, result);

  check(result.vectorscope.vectorscope_data->right.bins == signal, "HLG peak changed Cb/Cr");
  check(result.histogram.histograms.front().left.bins == pq, "HLG peak changed PQ");
  check_spike(result.histogram.histograms.front().right, bin_index_for_display_nits(31.416F), 800);
  check(std::abs(result.waveform.stats[1].peak_nits - 31.416F) < 0.01F, "HLG luminance waveform peak");

  job.options.color_modes = {Mode::Rgb, Mode::Rgb, Mode::Rgb};
  compute_native_hdr_scope_job(job, result);

  const float red_nits = 31.416F / 0.2627F;
  check_spike(result.histogram.histograms.front().right, bin_index_for_display_nits(red_nits), 800);
  check(std::abs(result.waveform.stats[1].peak_nits - red_nits) < 0.01F, "HLG RGB waveform peak");

  // Equal HLG signals should have different absolute light but identical signal scopes.
  job.left.frame->color_trc = AVCOL_TRC_ARIB_STD_B67;
  fill(*job.left.frame, {{49151, 0, 0}});

  for (auto mode : {Mode::Luminance, Mode::Rgb, Mode::Yuv}) {
    job.options.color_modes = {mode, mode, mode};
    compute_native_hdr_scope_job(job, result);

    const auto& data = result.histogram.histograms.front();
    check(result.vectorscope.vectorscope_data->left.bins == result.vectorscope.vectorscope_data->right.bins, "HLG peak affected the vectorscope");

    if (mode == Mode::Yuv) {
      check(data.left.bins == data.right.bins && result.waveform.stats[0].peak_rows == result.waveform.stats[1].peak_rows, "HLG peak affected YUV");
    } else {
      const float coeff = mode == Mode::Rgb ? 0.2627F : 1.0F;
      check_spike(data.left, bin_index_for_display_nits(40.847F / coeff), 800);
      check_spike(data.right, bin_index_for_display_nits(31.416F / coeff), 800);
      check(std::abs(result.waveform.stats[0].peak_nits - 40.847F / coeff) < 0.02F && std::abs(result.waveform.stats[1].peak_nits - 31.416F / coeff) < 0.02F, "independent HLG waveform peaks");
    }
  }

  // Full-range white sits exactly on a scope limit equal to the HLG peak.
  fill(*job.right.frame, {{65535, 65535, 65535}});
  job.options.histogram.max_nits = job.options.waveform.max_nits = 600;

  for (auto mode : {Mode::Luminance, Mode::Rgb}) {
    job.options.color_modes.histogram = job.options.color_modes.waveform = mode;
    compute_native_hdr_scope_job(job, result);

    check(result.histogram.histograms.front().right.above_range == 0, "HLG white counted as above the histogram limit");
    check(result.waveform.stats[1].peak_rows[0] == 0, "HLG white marked as above the waveform limit");
  }
}

void test_signal() {
  auto job = fixture(100, 1, Mode::Yuv);
  job.right.frame->color_trc = AVCOL_TRC_ARIB_STD_B67;
  job.levels.right.hlg = hdr_color::HlgReference(600);

  NativeHdrScopeCompleted result;
  compute_native_hdr_scope_job(job, result);

  // BT.2100 Table 6. The chroma axes run from -0.5 to +0.5.
  const double left[] = {0.2627, 0.5 - 0.2627 / 1.8814, 1};
  const double right[] = {0.0593, 1, 0.5 - 0.0593 / 1.4746};

  for (int c = 0; c < 3; ++c) {
    const auto& data = result.histogram.histograms[c];
    check_spike(data.left, std::min(255, static_cast<int>(256 * left[c])), 100);
    check_spike(data.right, std::min(255, static_cast<int>(256 * right[c])), 100);
    check(result.waveform.stats[0].peak_rows[c * 100] == std::lround(256 * (1 - left[c])), "PQ parade signal level");
    check(result.waveform.stats[1].peak_rows[c * 100] == std::lround(256 * (1 - right[c])), "HLG parade signal level");
  }

  check(!result.vectorscope.vectorscope_data->rgb_axes, "YUV vectorscope must keep chroma axes");

  fill(*job.left.frame, gray);
  fill(*job.right.frame, {{0, 65535, 65535}});
  job.options.histogram.component = 1;
  job.options.waveform.component = 2;

  compute_native_hdr_scope_job(job, result);
  check(result.histogram.histograms.size() == 1 && result.waveform.channels.count() == 1, "single component output");
  check_spike(result.histogram.histograms.front().left, 128, 100);
  check(result.waveform.stats[0].signal_max == 0 && result.waveform.stats[1].signal_max == -0.5F, "signed chroma readout");
  check(result.waveform.stats[0].peak_rows[0] == 128 && result.waveform.stats[1].peak_rows[0] == 256, "neutral and minimum Cr");
}

void test_pq_grid() {
  // Exercise all 16-bit codes and reuse the table at a new height and range.
  auto job = fixture(256, 256, Mode::Rgb);
  job.pane_width = 256;
  job.output_mask = kNativeHdrOutputHistogram | kNativeHdrOutputWaveform;
  job.options.histogram.component = job.options.waveform.component = 0;
  job.options.waveform.graticule = false;

  const auto* lut = hdr_color::hdr_rgb48_linearization_lut(AVCOL_TRC_SMPTE2084);
  const auto& thresholds = bin_min_nits_inclusive();

  for (int limit : {10000, 400}) {
    job.options.histogram.max_nits = job.options.waveform.max_nits = limit;
    job.pane_height = limit == 400 ? 127 : 241;

    PaneHistogram expected;
    std::vector<uint8_t> trace(job.pane_height * 256);

    for (int y = 0; y < 256; ++y) {
      auto* row = reinterpret_cast<uint16_t*>(job.left.frame->data[0] + y * job.left.frame->linesize[0]);

      for (int x = 0; x < 256; ++x) {
        const auto code = static_cast<uint16_t>(x * 256 + y);
        row[x * 3] = code;

        const float nits = lut[code];

        if (nits > limit) {
          ++expected.above_range;
          continue;
        }

        ++expected.bins[std::upper_bound(thresholds.begin(), thresholds.end(), nits) - thresholds.begin() - 1];
        trace[pq_spaced_plot_y(nits, 0, job.pane_height, limit) * 256 + x] = 1;
      }
    }

    NativeHdrScopeCompleted result;
    compute_native_hdr_scope_job(job, result);

    const auto& data = result.histogram.histograms.front().left;
    check(data.valid_total == 65536 && data.bins == expected.bins && data.above_range == expected.above_range, "PQ code table must preserve exact bin thresholds");

    for (size_t i = 0; i < trace.size(); ++i) {
      const auto offset = ((i / 256) * result.waveform.width + i % 256) * 3;
      check((result.waveform.rgb[offset] != 0) == (trace[i] != 0), "PQ table must preserve plot rows across range and size changes");
    }
  }
}

void test_sdr_and_mixed_modes() {
  auto job = fixture(100, 2, Mode::Rgb);
  auto& frame = *job.left.frame;
  frame.color_trc = AVCOL_TRC_BT709;
  frame.color_primaries = AVCOL_PRI_BT709;
  frame.colorspace = AVCOL_SPC_BT709;

  auto& right = *job.right.frame;
  right.color_trc = frame.color_trc;
  right.color_primaries = frame.color_primaries;
  right.colorspace = frame.colorspace;

  fill(right, red);
  job.levels.left.sdr_white_nits = 203;
  job.options.color_modes.waveform = Mode::Yuv;
  job.options.color_modes.vectorscope = Mode::Luminance;

  NativeHdrScopeCompleted result;
  compute_native_hdr_scope_job(job, result);

  const std::array<float, 3> nits{{0.627404F * 203, 0.069097F * 203, 0.016392F * 203}};

  for (int c = 0; c < 3; ++c) {
    check_spike(result.histogram.histograms[c].left, bin_index_for_display_nits(nits[c]), 200);
  }

  const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
  const auto& pane = result.vectorscope.vectorscope_data->left;
  check(pane.plot_transfer == hdr_vectorscope::PanePlotTransfer::SdrDerivedPq && pane.bins[hdr_vectorscope::flat_index_from_rgb48(pq[0], pq[1], pq[2])] == 200, "luminance mode retains Cb/Cr for SDR-derived PQ");

  const auto y = (0.2627 * pq[0] + 0.6780 * pq[1] + 0.0593 * pq[2]) / 65535;
  check(result.waveform.stats[0].peak_rows[0] == std::lround((1 - y) * 256), "SDR waveform uses derived PQ");

  const auto& data = result.histogram.histograms[0];
  check_spike(data.right, bin_index_for_display_nits(0.627404F * 100), 200);
  check(pane.bins != result.vectorscope.vectorscope_data->right.bins, "SDR-derived PQ vectorscope must use each input's white");
  check(result.waveform.stats[0].peak_rows[0] != result.waveform.stats[1].peak_rows[0], "SDR-derived YUV waveform must use each input's white");
}

void test_waveform_layouts(DisplayMode display) {
  for (Mode mode : {Mode::Rgb, Mode::Yuv}) {
    auto job = fixture(13, 4, mode);
    job.pane_width = 13;
    job.pane_height = 137;
    job.options.waveform.display = display;
    job.options.waveform.graticule = false;
    job.options.waveform.intensity = 0.5F;
    job.right.frame->color_trc = AVCOL_TRC_ARIB_STD_B67;

    // Include a gray pixel and a two-channel collision away from either edge.
    for (auto* f : {job.left.frame, job.right.frame}) {
      auto* row = reinterpret_cast<uint16_t*>(f->data[0]);
      std::copy(gray.begin(), gray.end(), row + 3 * 5);
      row[3 * 8] = row[3 * 8 + 1] = 12345;
    }

    NativeHdrWaveformResult wave;
    check(rasterize_native_hdr_waveform(job, wave), "three-channel waveform");

    const bool parade = display == DisplayMode::Parade;
    const bool stack = display == DisplayMode::Stack;

    const int width = parade ? 4 : 13;
    const int height = stack ? 45 : 137;
    check(wave.width == (parade ? 24 : 26) && wave.height == (stack ? 135 : 137), "layout fits odd pane dimensions");

    // Compare each plotted point and peak with an independent, isolated channel
    // rendered at the same resolution. Layout options must leave one channel intact.
    std::array<NativeHdrWaveformResult, 3> ref;

    job.pane_width = width;
    job.pane_height = height;

    for (int c = 0; c < 3; ++c) {
      job.options.waveform.component = c;
      check(rasterize_native_hdr_waveform(job, ref[c]) && ref[c].width == 2 * width && ref[c].height == height, "single component must fill pane");
    }

    for (int side : {0, 1}) {
      const auto& peaks = wave.stats[side].peak_rows;
      check(static_cast<int>(peaks.size()) == 3 * width, "one envelope per channel");

      for (int x = 0; x < width; ++x) {
        for (int c = 0; c < 3; ++c) {
          check(peaks[c * width + x] == ref[c].stats[side].peak_rows[x], "peak position changed with layout");
        }

        for (int y = 0; y < height; ++y) {
          const int src = (y * 2 * width + side * width + x) * 3;
          const int start = side * wave.width / 2 + x;

          unsigned mask = 0;

          for (int c = 0; c < 3; ++c) {
            const auto* pixel = ref[c].rgb.data() + src;

            if (display == DisplayMode::Overlay) {
              if (pixel[0] || pixel[1] || pixel[2]) {
                mask |= 1U << c;
              }
            } else {
              const int dst = ((y + (stack ? c * height : 0)) * wave.width + start + (parade ? c * width : 0)) * 3;
              check(std::equal(pixel, pixel + 3, wave.rgb.data() + dst), "trace must stay inside its pane and channel");
            }
          }

          if (display == DisplayMode::Overlay) {
            const auto color = overlay_color(wave.channels, mask);
            const auto* pixel = wave.rgb.data() + (y * wave.width + start) * 3;
            check(pixel[0] == int(color.r * 0.39F) && pixel[1] == int(color.g * 0.39F) && pixel[2] == int(color.b * 0.39F), "overlay combines each trace once");
          }
        }
      }
    }

    job.options.waveform.component = hdr_scope::kAllComponents;
    job.options.waveform.graticule = true;
    job.pane_width = job.pane_height = 1;

    check(rasterize_native_hdr_waveform(job, wave) && wave.width == (parade ? 6 : 2) && wave.height == (stack ? 3 : 1), "one pixel per plot at minimum size");

    for (const auto& stats : wave.stats) {
      check(stats.peak_rows == std::vector<int>(3, 0), "minimum size retains a peak for every channel");
    }
  }
}

void test_parallel_and_crop(DisplayMode display) {
  for (Mode mode : {Mode::Rgb, Mode::Yuv}) {
    auto job = fixture(526, 556, mode);
    job.fit = ConversionFit::Native;
    job.left_content_w = 514;
    job.left_content_h = 550;

    job.roi_x = 1;
    job.roi_y = 2;
    job.roi_w = 524;
    job.roi_h = 553;

    job.pane_width = 497;
    job.options.waveform.display = display;
    job.output_mask = kNativeHdrOutputHistogram | kNativeHdrOutputWaveform;

    fill(*job.left.frame, {{0, 0, 0}});

    // A one-pixel highlight between distribution rows must still reach the envelope.
    auto* row = reinterpret_cast<uint16_t*>(job.left.frame->data[0] + 4 * job.left.frame->linesize[0]);
    row[3 * 260] = 65535;

    NativeHdrScopeCompleted both;
    compute_native_hdr_scope_job(job, both);

    NativeHdrHistogramResult hist;
    NativeHdrWaveformResult wave;

    check(rasterize_native_hdr_histogram(job, hist) && rasterize_native_hdr_waveform(job, wave), "individual channel jobs");
    check(wave.stats[0].distribution_row_stride == 2 && wave.rgb == both.waveform.rgb && wave.stats[0].peak_rows == both.waveform.stats[0].peak_rows, "shared and separate scans agree on the raster and peaks");

    const auto& rows = wave.stats[0].peak_rows;
    check(rows.front() == kNoPeak && rows.back() == kNoPeak, "native padding leaves empty columns");

    const int columns = display == DisplayMode::Parade ? 165 : 497;
    const int signal_peak = display == DisplayMode::Stack ? 62 : 189;
    check(rows[259 * columns / 524] == (mode == Mode::Rgb ? 0 : signal_peak), "full scan preserves isolated highlights");

    for (int c = 0; c < 3; ++c) {
      const auto& data = hist.histograms[c];
      check(data.left.valid_total == 514 * 550 && data.right.valid_total == 524 * 553, "per-pane content bounds");
      check(data.left.bins == both.histogram.histograms[c].left.bins && data.right.bins == both.histogram.histograms[c].right.bins, "merged histograms");
    }

    check(hist.histograms.front().left.bins[mode == Mode::Rgb ? 255 : 67] == 1, "single highlight preserved once");
  }
}

void benchmark(const std::string& layout) {
  using Clock = std::chrono::steady_clock;

  for (auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67}) {
    for (int width : {1920, 3840}) {
      auto job = fixture(width, width * 9 / 16, Mode::Luminance);
      job.pane_width = 512;
      job.pane_height = 256;

      if (!layout.empty()) {
        job.options.histogram = hdr_scope::parse_histogram("display_mode=" + layout);
        job.options.waveform = hdr_scope::parse_waveform("display=" + layout);
      }

      // Use distinct, deterministic RGB ramps with high-frequency variation.
      for (int side : {0, 1}) {
        auto& frame = *(side ? job.right.frame : job.left.frame);
        frame.color_trc = trc;

        const int seed = side + 1;

        for (int y = 0; y < frame.height; ++y) {
          auto* row = reinterpret_cast<uint16_t*>(frame.data[0] + y * frame.linesize[0]);

          for (int x = 0; x < width; ++x) {
            for (int c = 0; c < 3; ++c) {
              const uint32_t v = seed * 1319 + x * 731 + y * 1259 + c * 4133;
              const int ramp = (x * 31327 / width + y * 14343 / frame.height + c * 2857 + seed * 5023) % 46000;

              row[3 * x + c] = ramp + ((v * (v + 331)) >> 18);
            }
          }
        }
      }

      for (auto mode : {Mode::Luminance, Mode::Rgb, Mode::Yuv}) {
        job.options.color_modes = {mode, mode == Mode::Rgb ? Mode::Rgb : Mode::Yuv, mode};

        NativeHdrScopeCompleted result;
        std::vector<double> samples;

        for (int i = -4; i < 31; ++i) {
          const auto start = Clock::now();

          compute_native_hdr_scope_job(job, result);

          const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start);
          check(result.histogram.ok && result.waveform.ok && result.vectorscope.ok, "benchmark requires all scopes");

          if (i >= 0) {
            samples.push_back(elapsed.count());
          }
        }

        std::sort(samples.begin(), samples.end());

        const auto name = mode == Mode::Rgb ? "rgb" : mode == Mode::Yuv ? "yuv" : "luminance";
        std::cout << hdr_color::native_hdr_transfer_label(trc) << " " << width << "x" << job.roi_h << " " << name << " median " << samples[samples.size() / 2] << " ms" << std::endl;
      }
    }
  }
}
}  // namespace

int main(int argc, char** argv) {
  struct Release {
    ~Release() {
      release_histogram_row_workers();
      release_waveform_row_workers();
      hdr_vectorscope::release_vectorscope_row_workers();
    }
  } release;

  try {
    test_rgb();
    test_wide_sdr();
    test_hlg_peak();
    test_signal();
    test_pq_grid();
    test_sdr_and_mixed_modes();

    for (auto display : {DisplayMode::Stack, DisplayMode::Parade, DisplayMode::Overlay}) {
      test_waveform_layouts(display);
      test_parallel_and_crop(display);
    }

    if (argc > 1 && std::string(argv[1]) == "--benchmark") {
      benchmark(argc > 2 ? argv[2] : "");
    }

    std::cout << "OK test_hdr_scope_channels\n";
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
}
