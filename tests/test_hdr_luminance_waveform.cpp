#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#include "hdr_color.h"
#include "hdr_luminance_waveform.h"
#include "hdr_luminance_waveform_slice.h"
extern "C" {
#include <libavutil/imgutils.h>
}

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

uint16_t pq_sample(const float nits) {
  const float pq = hdr_color::linear_nits_to_pq_signal(nits);

  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, pq)) * 65535.0F));
}

uint16_t hlg_sample(const float signal) {
  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, signal)) * 65535.0F));
}

struct FrameHolder {
  AVFrame* frame{nullptr};

  explicit FrameHolder(const int w, const int h, const AVColorTransferCharacteristic trc) {
    frame = av_frame_alloc();
    frame->width = w;
    frame->height = h;
    frame->format = AV_PIX_FMT_RGB48LE;
    frame->color_trc = trc;
    frame->color_range = AVCOL_RANGE_JPEG;

    av_frame_get_buffer(frame, 32);
  }

  ~FrameHolder() { av_frame_free(&frame); }

  void fill_neutral_pq(const float nits) { fill_neutral(pq_sample(nits)); }

  void fill_neutral(const uint16_t s) {
    for (int y = 0; y < frame->height; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);

      for (int x = 0; x < frame->width; ++x) {
        row[x * 3 + 0] = s;
        row[x * 3 + 1] = s;
        row[x * 3 + 2] = s;
      }
    }
  }

  void set_pixel_pq(const int x, const int y, const float nits) {
    const uint16_t s = pq_sample(nits);
    uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);
    row[x * 3 + 0] = s;
    row[x * 3 + 1] = s;
    row[x * 3 + 2] = s;
  }
};

int test_pq_patch_y_nits() {
  hdr_color::ensure_pq_rgb48_lut_initialized();

  const uint16_t s = pq_sample(400.0F);
  const float y = hdr_luminance_waveform::absolute_y_nits_from_rgb48(s, s, s, AVCOL_TRC_SMPTE2084);

  if (std::fabs(y - 400.0F) > 2.0F) {
    return fail("PQ neutral patch Y nits");
  }

  return EXIT_SUCCESS;
}

int test_hlg_neutral_y_nits() {
  hdr_color::ensure_hlg_rgb48_lut_initialized();

  const uint16_t s = hlg_sample(0.75F);
  const float y = hdr_luminance_waveform::absolute_y_nits_from_rgb48(s, s, s, AVCOL_TRC_ARIB_STD_B67);

  if (std::fabs(y - 203.0F) > 4.0F) {
    return fail("HLG 0.75 neutral Y nits");
  }

  return EXIT_SUCCESS;
}

int test_both_panes_fixed_same_scale() {
  FrameHolder left(64, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder right(64, 32, AVCOL_TRC_SMPTE2084);

  left.fill_neutral_pq(203.0F);
  right.fill_neutral_pq(4000.0F);

  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::array<hdr_luminance_waveform::PaneStats, 2> stats;

  if (!hdr_luminance_waveform::build_hstack_waveform_bitmap(*left.frame, *right.frame, ConversionFit::Stretch, 64, 32, 64, 32, 0, 0, 64, 32, 128, 64, rgb, layout, stats)) {
    return fail("hstack build");
  }

  if (!stats[0].has_samples || !stats[1].has_samples || std::lround(stats[0].peak_nits) != 203 || std::lround(stats[1].peak_nits) != 4000) {
    return fail("waveform must retain both pane peaks");
  }

  if (stats[0].distribution_row_stride != 1 || stats[1].distribution_row_stride != 1) {
    return fail("short waveforms should sample every row");
  }

  hdr_luminance_waveform::PanePlotParams params;
  params.plot_y = 4;
  params.plot_h = 44;

  const int y203 = hdr_luminance_waveform::nits_to_pq_spaced_plot_y(203.0F, params);
  const int y4k = hdr_luminance_waveform::nits_to_pq_spaced_plot_y(4000.0F, params);

  if (y203 <= y4k) {
    return fail("PQ-spaced axis: 203 must plot below 4000 on screen");
  }

  return EXIT_SUCCESS;
}

int test_black_visible_at_bottom() {
  FrameHolder frame(32, 32, AVCOL_TRC_SMPTE2084);
  frame.fill_neutral_pq(0.0F);

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(32, 32, 0, 0, 32, 32);
  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::PanePlotParams params;
  hdr_luminance_waveform::PaneStats stats;

  hdr_luminance_waveform::raster_waveform_pane(*frame.frame, horizon, ConversionFit::Stretch, 32, 32, 96, 64, AVCOL_TRC_SMPTE2084, rgb, params, stats);
  const int bottom_y = hdr_luminance_waveform::nits_to_pq_spaced_plot_y(0.0F, params);
  int marks = 0;

  for (int x = params.plot_x; x < params.plot_x + params.plot_w; ++x) {
    const size_t idx = (static_cast<size_t>(bottom_y) * 96 + static_cast<size_t>(x)) * 3;

    if (rgb[idx] > 100) {
      marks++;
    }
  }

  if (marks < params.plot_w / 4) {
    return fail("black (0 nit) trace must be visible along bottom");
  }

  return EXIT_SUCCESS;
}

int test_native_padding_column_map() {
  FrameHolder frame(320, 240, AVCOL_TRC_SMPTE2084);
  frame.fill_neutral_pq(50.0F);

  const int content_x = (320 - 64) / 2;
  const int content_y = (240 - 64) / 2;

  frame.set_pixel_pq(content_x + 10, content_y + 8, 800.0F);

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(320, 240, 0, 0, 320, 240);
  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::PanePlotParams params;
  hdr_luminance_waveform::PaneStats stats;

  hdr_luminance_waveform::raster_waveform_pane(*frame.frame, horizon, ConversionFit::Native, 64, 64, 128, 64, AVCOL_TRC_SMPTE2084, rgb, params, stats);

  if (stats.peak_nits < 750.0F) {
    return fail("padding-excluded peak must include bright content patch");
  }

  const int canvas_x = content_x + 10;
  const int ox = params.plot_x + hdr_luminance_waveform::canvas_x_to_plot_column(canvas_x, horizon, params.plot_w);
  int bright_in_column = 0;

  for (int y = params.plot_y; y < params.plot_y + params.plot_h; ++y) {
    const size_t idx = (static_cast<size_t>(y) * 128 + static_cast<size_t>(ox)) * 3;

    if (rgb[idx] > 200 || rgb[idx + 1] > 170) {
      bright_in_column++;
    }
  }

  if (bright_in_column < 1) {
    return fail("canvas-aligned column for padded content");
  }

  return EXIT_SUCCESS;
}

int test_single_pixel_outlier_row() {
  FrameHolder frame(64, 64, AVCOL_TRC_SMPTE2084);
  frame.fill_neutral_pq(100.0F);

  const int x = 20;
  const int y = 37;

  frame.set_pixel_pq(x, y, 1000.0F);

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(64, 64, 0, 0, 64, 64);
  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::PanePlotParams params;
  hdr_luminance_waveform::PaneStats stats;

  hdr_luminance_waveform::raster_waveform_pane(*frame.frame, horizon, ConversionFit::Stretch, 64, 64, 128, 72, AVCOL_TRC_SMPTE2084, rgb, params, stats);

  if (stats.peak_nits < 990.0F) {
    return fail("full scan must catch single-pixel outlier");
  }

  const int ox = params.plot_x + hdr_luminance_waveform::canvas_x_to_plot_column(x, horizon, params.plot_w);
  const int py = hdr_luminance_waveform::nits_to_pq_spaced_plot_y(1000.0F, params);

  const size_t idx = (static_cast<size_t>(py) * 128 + static_cast<size_t>(ox)) * 3;
  if (rgb[idx] < 200 && rgb[idx + 1] < 180) {
    return fail("outlier must plot at PQ-spaced 1000 nit row");
  }

  return EXIT_SUCCESS;
}

int test_graticule_not_erasing_1000_nit_trace() {
  FrameHolder frame(48, 48, AVCOL_TRC_SMPTE2084);
  frame.fill_neutral_pq(1000.0F);

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(48, 48, 0, 0, 48, 48);
  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::PanePlotParams params;
  hdr_luminance_waveform::PaneStats stats;

  hdr_luminance_waveform::raster_waveform_pane(*frame.frame, horizon, ConversionFit::Stretch, 48, 48, 96, 56, AVCOL_TRC_SMPTE2084, rgb, params, stats);
  const int py = hdr_luminance_waveform::nits_to_pq_spaced_plot_y(1000.0F, params);
  int bright = 0;

  for (int x = params.plot_x; x < params.plot_x + params.plot_w; ++x) {
    const size_t idx = (static_cast<size_t>(py) * 96 + static_cast<size_t>(x)) * 3;

    if (rgb[idx] > 150) {
      bright++;
    }
  }

  if (bright < params.plot_w / 2) {
    return fail("1000 nit flat field must remain visible over graticule");
  }

  return EXIT_SUCCESS;
}

int test_plot_y_lut_graticule() {
  constexpr int kDefaultPlotY = 4;
  constexpr int kDefaultPlotH = 108;

  const int err = hdr_luminance_waveform::pq_plot_y_lut_max_graticule_error(kDefaultPlotY, kDefaultPlotH);
  if (err > 1) {
    return fail("PQ plot-Y LUT graticule error for nits>=16");
  }

  return EXIT_SUCCESS;
}

int test_waveform_range() {
  using namespace hdr_luminance_waveform;

  // Change limits without changing dimensions to exercise LUT invalidation.
  for (const int limit : {10000, 1000, 100, 203, 1234, 4000, 10000}) {
    const int height = 431;

    for (int code = 0; code <= 65535; code += 7) {
      const float nits = hdr_color::pq_rgb48_full_range_sample_to_nits(static_cast<uint16_t>(code));
      const int y = pq_spaced_plot_row_lookup(nits, 0, height, limit);
      const int exact = pq_spaced_plot_y(nits, 0, height, limit);

      if (y < 0 || y >= height || std::abs(y - exact) > 1 || (nits > limit && y != 0)) {
        return fail("PQ lookup for a custom waveform range");
      }
    }

    if (pq_spaced_plot_row_lookup(0, 0, height, limit) != height - 1 || pq_spaced_plot_row_lookup(limit, 0, height, limit) != 0) {
      return fail("waveform must span black to the selected maximum");
    }
  }

  FrameHolder frame(16, 600, AVCOL_TRC_SMPTE2084);
  frame.fill_neutral_pq(203);
  frame.set_pixel_pq(7, 599, 1100);  // Peak outside the sampled trace rows.

  const auto horizon = shared_waveform_horizon(16, 600, 0, 0, 16, 600);
  hdr_scope::WaveformOptions options;
  options.max_nits = 1000;
  options.graticule = false;

  std::vector<uint8_t> rgb;
  PaneStats stats;
  PanePlotParams plot;

  for (const float intensity : {1.0F, 0.5F, 0.0F}) {
    options.intensity = intensity;
    raster_waveform_pane(*frame.frame, horizon, ConversionFit::Stretch, 16, 600, 16, 240, AVCOL_TRC_SMPTE2084, rgb, plot, stats, {}, options);

    const int y = pq_spaced_plot_y(203, 0, 240, 1000);

    const auto pixel = [&](int x, int row, int channel) { return rgb[(row * 16 + x) * 3 + channel]; };
    if (stats.peak_nits < 1099 || stats.peak_rows[7] != kPeakAboveRange || pixel(7, 0, 0) != 255 || pixel(7, 0, 1) != 115 || pixel(0, 0, 0) != 0) {
      return fail("over-range column must be marked even with intensity zero and no graticule");
    }

    if (pixel(0, y, 0) != std::lround(255 * intensity) || pixel(7, y, 2) != std::lround(235 * intensity)) {
      return fail("intensity scales both the peak and the distribution");
    }
  }

  return EXIT_SUCCESS;
}

int test_low_nits_exact_plot_rows() {
  constexpr int plot_y = 4;
  constexpr int plot_h = 108;

  hdr_luminance_waveform::PanePlotParams pane;
  pane.plot_y = plot_y;
  pane.plot_h = plot_h;

  const int y0 = hdr_luminance_waveform::pq_spaced_plot_row_lookup(0.0F, plot_y, plot_h);

  for (const float nits : {0.1F, 0.5F, 0.9F}) {
    const int yn = hdr_luminance_waveform::pq_spaced_plot_row_lookup(nits, plot_y, plot_h);
    if (yn >= y0) {
      return fail("sub-1 nit luminance must plot above PQ black row");
    }

    const int exact = hdr_luminance_waveform::nits_to_pq_spaced_plot_y(nits, pane);
    if (yn != exact) {
      return fail("sub-16 nits must use exact PQ-Y mapping");
    }
  }

  return EXIT_SUCCESS;
}

static void set_waveform_row_slices_env(const int slices) {
  constexpr const char* name = "HDR_WAVEFORM_ROW_SLICES";
  const std::string value = slices > 0 ? std::to_string(slices) : "";

#ifdef _WIN32
  const int result = _putenv_s(name, value.c_str());
#else
  const int result = value.empty() ? unsetenv(name) : setenv(name, value.c_str(), 1);
#endif

  if (result != 0) {
    std::cerr << "FAIL: could not update " << name << '\n';
    std::exit(EXIT_FAILURE);
  }
}

static bool bitmaps_equal(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

int test_hlg_peak_in_unsampled_batch_tail() {
  constexpr int frame_w = 141;
  constexpr int frame_h = 545;
  constexpr int pane_w = 200;
  constexpr int pane_h = 150;
  constexpr int peak_x = 136;
  constexpr int peak_y = 542;

  constexpr auto trc = AVCOL_TRC_ARIB_STD_B67;

  FrameHolder frame(frame_w, frame_h, trc);
  const uint16_t background = hlg_sample(0.55F);

  frame.fill_neutral(background);

  auto pixel = [&](const int x, const int y) { return reinterpret_cast<uint16_t*>(frame.frame->data[0] + y * frame.frame->linesize[0]) + x * 3; };

  auto* peak = pixel(peak_x, peak_y);
  peak[0] = hlg_sample(1.0F);
  peak[1] = hlg_sample(0.95F);
  peak[2] = hlg_sample(0.5F);

  // A brighter pixel outside the ROI must not become the peak.
  auto* outside = pixel(peak_x + 1, peak_y);
  outside[0] = outside[1] = outside[2] = 65535;

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(frame_w, frame_h, 4, 1, 133, 542);
  const float expected = hdr_luminance_waveform::absolute_y_nits_from_rgb48(peak[0], peak[1], peak[2], trc);
  const float background_y = hdr_luminance_waveform::absolute_y_nits_from_rgb48(background, background, background, trc);

  std::vector<uint8_t> reference;

  for (const int slices : {0, 2, 4, 8}) {
    set_waveform_row_slices_env(slices);

    std::vector<uint8_t> rgb;
    hdr_luminance_waveform::PanePlotParams params;
    hdr_luminance_waveform::PaneStats stats;

    hdr_luminance_waveform::raster_waveform_pane(*frame.frame, horizon, ConversionFit::Stretch, frame_w, frame_h, pane_w, pane_h, trc, rgb, params, stats);

    if (stats.distribution_row_stride != 2 || (peak_y - horizon.y) % stats.distribution_row_stride == 0 || !stats.has_samples || std::fabs(stats.peak_nits - expected) > 0.001F) {
      return fail("HLG full scan must keep a colored peak in the batch tail on an unsampled row");
    }

    const int ox = params.plot_x + hdr_luminance_waveform::canvas_x_to_plot_column(peak_x, horizon, params.plot_w);

    auto color_at = [&](const float nits, const uint8_t r, const uint8_t g, const uint8_t b) {
      const int y = hdr_luminance_waveform::pq_spaced_plot_row_lookup(nits, params.plot_y, params.plot_h);
      const size_t idx = (static_cast<size_t>(y) * pane_w + static_cast<size_t>(ox)) * 3;

      return rgb[idx] == r && rgb[idx + 1] == g && rgb[idx + 2] == b;
    };

    if (!color_at(expected, 255, 220, 110) || !color_at(background_y, 140, 184, 235)) {
      return fail("HLG peak and trace must plot in their own display-nits rows");
    }

    if (slices == 0) {
      reference = std::move(rgb);
    } else if (!bitmaps_equal(reference, rgb)) {
      return fail("HLG unsampled batch-tail peak differs between serial and sliced scans");
    }
  }

  set_waveform_row_slices_env(0);

  return EXIT_SUCCESS;
}

static int build_hstack_case(const AVFrame& left, const AVFrame& right, ConversionFit fit, int lcw, int lch, int rcw, int rch, int rx, int ry, int rw, int rh, int pw, int ph, std::vector<uint8_t>& rgb) {
  hdr_luminance_waveform::HstackLayout layout;
  std::array<hdr_luminance_waveform::PaneStats, 2> stats;

  return hdr_luminance_waveform::build_hstack_waveform_bitmap(left, right, fit, lcw, lch, rcw, rch, rx, ry, rw, rh, pw, ph, rgb, layout, stats);
}

int test_row_slice_bitmap_parity() {
  set_waveform_row_slices_env(8);

  if (hdr_luminance_waveform::configured_waveform_row_slices() != 8) {
    return fail("explicit eight-slice budget must not be clamped to four");
  }

  if (hdr_luminance_waveform::effective_waveform_row_slices(64, 3840) != 1) {
    return fail("small row counts should still use the serial path");
  }

  struct Scenario {
    const char* name;
    AVColorTransferCharacteristic trc;
    int fw;
    int fh;
    ConversionFit fit;

    int lcw;
    int lch;
    int rcw;
    int rch;

    int roi_x;
    int roi_y;
    int roi_w;
    int roi_h;

    int pane_w;
    int pane_h;
  };

  const Scenario scenarios[] = {
      {"pq_tiny", AVCOL_TRC_SMPTE2084, 64, 32, ConversionFit::Stretch, 64, 32, 64, 32, 0, 0, 64, 32, 128, 64},
      {"pq_odd_roi", AVCOL_TRC_SMPTE2084, 96, 72, ConversionFit::Stretch, 96, 72, 96, 72, 13, 17, 55, 41, 140, 68},
      {"pq_outlier", AVCOL_TRC_SMPTE2084, 64, 64, ConversionFit::Stretch, 64, 64, 64, 64, 0, 0, 64, 64, 128, 72},
      {"pq_native_pad", AVCOL_TRC_SMPTE2084, 320, 240, ConversionFit::Native, 64, 64, 64, 64, 0, 0, 320, 240, 128, 64},
      {"pq_slice_rows", AVCOL_TRC_SMPTE2084, 512, 300, ConversionFit::Stretch, 512, 300, 512, 300, 0, 0, 512, 300, 256, 96},
      {"hlg_slice_rows", AVCOL_TRC_ARIB_STD_B67, 512, 300, ConversionFit::Stretch, 512, 300, 512, 300, 0, 0, 512, 300, 256, 96},
  };

  for (const Scenario& sc : scenarios) {
    FrameHolder left(sc.fw, sc.fh, sc.trc);
    FrameHolder right(sc.fw, sc.fh, sc.trc);

    left.fill_neutral_pq(sc.trc == AVCOL_TRC_SMPTE2084 ? 203.0F : 400.0F);
    right.fill_neutral_pq(sc.trc == AVCOL_TRC_SMPTE2084 ? 1000.0F : 700.0F);

    if (std::strcmp(sc.name, "pq_outlier") == 0) {
      left.set_pixel_pq(20, 37, 1000.0F);
    }

    if (std::strcmp(sc.name, "pq_native_pad") == 0) {
      const int cx = (sc.fw - 64) / 2;
      const int cy = (sc.fh - 64) / 2;

      left.set_pixel_pq(cx + 10, cy + 8, 800.0F);
    }

    std::vector<uint8_t> reference;

    set_waveform_row_slices_env(0);

    if (!build_hstack_case(*left.frame, *right.frame, sc.fit, sc.lcw, sc.lch, sc.rcw, sc.rch, sc.roi_x, sc.roi_y, sc.roi_w, sc.roi_h, sc.pane_w, sc.pane_h, reference)) {
      return fail(std::string("slice parity reference build: ") + sc.name);
    }

    for (const int slices : {2, 4, 8}) {
      std::vector<uint8_t> candidate;

      set_waveform_row_slices_env(slices);

      if (!build_hstack_case(*left.frame, *right.frame, sc.fit, sc.lcw, sc.lch, sc.rcw, sc.rch, sc.roi_x, sc.roi_y, sc.roi_w, sc.roi_h, sc.pane_w, sc.pane_h, candidate)) {
        return fail(std::string("slice parity build: ") + sc.name);
      }

      if (!bitmaps_equal(reference, candidate)) {
        return fail(std::string("row-slice bitmap mismatch vs serial: ") + sc.name + " slices=" + std::to_string(slices));
      }
    }
  }

  set_waveform_row_slices_env(0);

  return EXIT_SUCCESS;
}

int test_mixed_transfer_panes() {
  FrameHolder pq(32, 32, AVCOL_TRC_SMPTE2084);
  FrameHolder hlg(32, 32, AVCOL_TRC_ARIB_STD_B67);
  hlg.fill_neutral(hlg_sample(0.75F));
  pq.fill_neutral_pq(203.0F);

  constexpr int pane_w = 128, pane_h = 256;
  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::array<hdr_luminance_waveform::PaneStats, 2> stats;

  const auto build = [&](const AVFrame& l, const AVFrame& r) { return hdr_luminance_waveform::build_hstack_waveform_bitmap(l, r, ConversionFit::Stretch, 32, 32, 32, 32, 0, 0, 32, 32, pane_w, pane_h, rgb, layout, stats); };

  const auto peak_row = [&](int pane_x) {
    for (int y = 0; y < pane_h; ++y) {
      const auto idx = (y * layout.out_width + pane_x) * 3;
      if (rgb[idx] == 255 && rgb[idx + 1] == 220 && rgb[idx + 2] == 110) {
        return y;
      }
    }

    return -1;
  };

  if (!build(*pq.frame, *hlg.frame) || peak_row(0) < 0 || peak_row(pane_w) < 0 || std::abs(peak_row(0) - peak_row(pane_w)) > 1) {
    return fail("matched mixed-transfer planes should align on one waveform scale");
  }

  pq.fill_neutral_pq(228.0F);

  if (!build(*hlg.frame, *pq.frame) || peak_row(0) < 0 || peak_row(pane_w) < 0 || peak_row(pane_w) >= peak_row(0)) {
    return fail("a brighter PQ patch should plot higher, also after changing sides");
  }

  return EXIT_SUCCESS;
}

int test_sdr_pane_nits() {
  FrameHolder sdr(32, 32, AVCOL_TRC_BT709);
  FrameHolder pq(32, 32, AVCOL_TRC_SMPTE2084);

  sdr.fill_neutral(32768);
  pq.fill_neutral_pq(38.46F);

  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::array<hdr_luminance_waveform::PaneStats, 2> stats;

  const auto render = [&](const float white) { return hdr_luminance_waveform::build_hstack_waveform_bitmap(*sdr.frame, *pq.frame, ConversionFit::Stretch, 32, 32, 32, 32, 0, 0, 32, 32, 128, 256, rgb, layout, stats, {white}); };

  if (!render(203.0F) || std::lround(stats[0].peak_nits) != 38 || std::lround(stats[1].peak_nits) != 38) {
    return fail("SDR/PQ waveform must share the selected 203-nit reference");
  }

  if (!render(100.0F) || std::lround(stats[0].peak_nits) != 19 || std::lround(stats[1].peak_nits) != 38) {
    return fail("changing SDR white must move only the SDR waveform");
  }

  return EXIT_SUCCESS;
}

int test_invalid_transfer() {
  FrameHolder left(16, 16, AVCOL_TRC_UNSPECIFIED);
  FrameHolder right(16, 16, AVCOL_TRC_SMPTE2084);

  left.fill_neutral_pq(100.0F);
  right.fill_neutral_pq(100.0F);

  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::array<hdr_luminance_waveform::PaneStats, 2> stats;

  if (hdr_luminance_waveform::build_hstack_waveform_bitmap(*left.frame, *right.frame, ConversionFit::Stretch, 16, 16, 16, 16, 0, 0, 16, 16, 64, 32, rgb, layout, stats)) {
    return fail("invalid transfer must fail closed");
  }

  return EXIT_SUCCESS;
}

double bench_median_ms(std::vector<double> samples) {
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

int bench_4k_if_requested() {
  if (std::getenv("HDR_WAVEFORM_BENCH") == nullptr) {
    return EXIT_SUCCESS;
  }

  auto make_frame = [](const int w, const int h, const AVColorTransferCharacteristic trc) {
    FrameHolder holder(w, h, trc);

    for (int y = 0; y < h; ++y) {
      uint16_t* row = reinterpret_cast<uint16_t*>(holder.frame->data[0] + y * holder.frame->linesize[0]);

      for (int x = 0; x < w; ++x) {
        const uint16_t v = static_cast<uint16_t>((x * 19 + y * 37) ^ (x << 2));
        row[x * 3 + 0] = v;
        row[x * 3 + 1] = static_cast<uint16_t>(v ^ 0x2c17U);
        row[x * 3 + 2] = static_cast<uint16_t>((v >> 3) ^ 0x6a31U);
      }
    }

    return holder;
  };

  const struct SizeTag {
    int w;
    int h;
    const char* label;
  } sizes[] = {{1920, 1080, "1920x1080"}, {3840, 2160, "3840x2160"}};

  std::vector<uint8_t> rgb;
  hdr_luminance_waveform::HstackLayout layout;
  std::array<hdr_luminance_waveform::PaneStats, 2> stats;

  constexpr int kRuns = 7;

  for (const auto& size : sizes) {
    FrameHolder pq_left = make_frame(size.w, size.h, AVCOL_TRC_SMPTE2084);
    FrameHolder pq_right = make_frame(size.w, size.h, AVCOL_TRC_SMPTE2084);

    FrameHolder hlg_left = make_frame(size.w, size.h, AVCOL_TRC_ARIB_STD_B67);
    FrameHolder hlg_right = make_frame(size.w, size.h, AVCOL_TRC_ARIB_STD_B67);

    auto run_with_slices = [&](const AVFrame& l, const AVFrame& r, const char* tag, const int slices) {
      set_waveform_row_slices_env(slices);

      for (int i = 0; i < 2; ++i) {
        hdr_luminance_waveform::build_hstack_waveform_bitmap(l, r, ConversionFit::Stretch, size.w, size.h, size.w, size.h, 0, 0, size.w, size.h, 512, 128, rgb, layout, stats);
      }

      std::vector<double> samples;
      samples.reserve(kRuns);

      for (int i = 0; i < kRuns; ++i) {
        const auto t0 = std::chrono::steady_clock::now();

        hdr_luminance_waveform::build_hstack_waveform_bitmap(l, r, ConversionFit::Stretch, size.w, size.h, size.w, size.h, 0, 0, size.w, size.h, 512, 128, rgb, layout, stats);

        const auto t1 = std::chrono::steady_clock::now();
        samples.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
      }

      const std::string slice_tag = slices <= 0 ? "serial" : "slices" + std::to_string(slices);
      const auto minmax = std::minmax_element(samples.begin(), samples.end());

      std::cout << "BENCH synthetic CPU " << tag << " " << size.label << " hstack " << slice_tag << " median=" << bench_median_ms(samples) << " ms min=" << *minmax.first << " ms max=" << *minmax.second << " ms\n";
    };

    for (const int slices : {0, 2, 4, 8}) {
      run_with_slices(*pq_left.frame, *pq_right.frame, "PQ", slices);
      run_with_slices(*hlg_left.frame, *hlg_right.frame, "HLG", slices);
    }
  }

  set_waveform_row_slices_env(0);

  return EXIT_SUCCESS;
}

}  // namespace

int main() {
  const struct {
    const char* name;
    int (*fn)();
  } cases[] = {
      {"pq_patch", test_pq_patch_y_nits},
      {"hlg_neutral", test_hlg_neutral_y_nits},
      {"same_scale_lr", test_both_panes_fixed_same_scale},
      {"black_bottom", test_black_visible_at_bottom},
      {"padding_map", test_native_padding_column_map},
      {"outlier_pixel", test_single_pixel_outlier_row},
      {"hlg_batch_tail_peak", test_hlg_peak_in_unsampled_batch_tail},
      {"graticule_1k", test_graticule_not_erasing_1000_nit_trace},
      {"lut_graticule", test_plot_y_lut_graticule},
      {"low_nits_exact", test_low_nits_exact_plot_rows},
      {"range", test_waveform_range},
      {"mixed_transfer", test_mixed_transfer_panes},
      {"sdr_nits", test_sdr_pane_nits},
      {"invalid_trc", test_invalid_transfer},
      {"row_slice_parity", test_row_slice_bitmap_parity},
  };

  if (bench_4k_if_requested() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  for (const auto& c : cases) {
    if (c.fn() != EXIT_SUCCESS) {
      std::cerr << "in " << c.name << "\n";
      return EXIT_FAILURE;
    }
  }

  std::cout << "test_hdr_luminance_waveform: OK\n";
  std::cout << "  axis: configurable PQ-Y LUT; peaks=full scan; trace capped ~540 rows/pane\n";
  std::cout << "  interactive HDR waveform on macOS/Windows: hardware-unverified\n";

  return EXIT_SUCCESS;
}