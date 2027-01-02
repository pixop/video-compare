#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include "format_converter.h"
#include "hdr_color.h"
#include "hdr_metadata.h"
#include "hdr_vectorscope.h"
extern "C" {
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr int kW = 16;
constexpr int kH = 8;
constexpr float kRef = hdr_color::kWindowsScrgbContentWhiteNits;

bool near(float a, float b, float eps) {
  return std::fabs(a - b) <= eps;
}

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

uint16_t pq_sample_from_nits(float nits) {
  const float pq = hdr_color::linear_nits_to_pq_signal(nits);

  return static_cast<uint16_t>(std::lround(std::min(1.0F, std::max(0.0F, pq)) * 65535.0F));
}

void fill_rgb48_patch(AVFrame* frame, const int x, const int y, const float r_nits, const float g_nits, const float b_nits) {
  uint16_t* row = reinterpret_cast<uint16_t*>(frame->data[0] + y * frame->linesize[0]);
  row[x * 3 + 0] = pq_sample_from_nits(r_nits);
  row[x * 3 + 1] = pq_sample_from_nits(g_nits);
  row[x * 3 + 2] = pq_sample_from_nits(b_nits);
}

void fill_solid_rect_rgb48(AVFrame* frame, const int x0, const int y0, const int x1, const int y1, const float r_nits, const float g_nits, const float b_nits) {
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      fill_rgb48_patch(frame, x, y, r_nits, g_nits, b_nits);
    }
  }
}

std::array<float, 3> scrgb_at(const AVFrame* frame, const int x, const int y) {
  const uint16_t* row = reinterpret_cast<const uint16_t*>(frame->data[0] + y * frame->linesize[0]);
  const uint16_t* px = row + x * 3;

  return hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(px[0], px[1], px[2], AVCOL_TRC_SMPTE2084, kRef);
}

std::array<float, 3> expected_nits_at(const AVFrame* ref, const int x, const int y) {
  const uint16_t* row = reinterpret_cast<const uint16_t*>(ref->data[0] + y * ref->linesize[0]);
  const uint16_t* px = row + x * 3;

  return {
      hdr_color::pq_rgb48_full_range_sample_to_nits(px[0]),
      hdr_color::pq_rgb48_full_range_sample_to_nits(px[1]),
      hdr_color::pq_rgb48_full_range_sample_to_nits(px[2]),
  };
}

bool encode_rgb48_to_yuv420p10_mpeg(const AVFrame* src, AVFrame* dst) {
  SwsContext* ctx = sws_getContext(src->width, src->height, AV_PIX_FMT_RGB48LE, dst->width, dst->height, AV_PIX_FMT_YUV420P10LE, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (ctx == nullptr) {
    return false;
  }

  const int* coeffs = sws_getCoefficients(SWS_CS_BT2020);
  sws_setColorspaceDetails(ctx, coeffs, 1, coeffs, 0, 0, 1 << 16, 1 << 16);

  const int ret = sws_scale(ctx, src->data, src->linesize, 0, src->height, dst->data, dst->linesize);

  sws_freeContext(ctx);

  if (ret <= 0) {
    return false;
  }

  dst->color_range = AVCOL_RANGE_MPEG;
  dst->color_primaries = AVCOL_PRI_BT2020;
  dst->color_trc = AVCOL_TRC_SMPTE2084;
  dst->colorspace = AVCOL_SPC_BT2020_NCL;

  return true;
}

int sample_patch(const AVFrame* rgb48, const int label_x) {
  constexpr int y = 3;
  const auto scrgb = scrgb_at(rgb48, label_x, y);
  const auto nits = expected_nits_at(rgb48, label_x, y);

  if (label_x == 2) {
    if (scrgb[0] > 0.04F || scrgb[1] > 0.04F || scrgb[2] > 0.04F) {
      return fail("PQ black patch scrgb too high after YUV limited round-trip");
    }

    if (nits[0] > 1.0F || nits[1] > 1.0F || nits[2] > 1.0F) {
      return fail("PQ black patch nits too high");
    }

    return EXIT_SUCCESS;
  }

  if (label_x == 7) {
    const float expected = 100.0F / kRef;
    if (!near(scrgb[0], expected, 0.12F) || !near(scrgb[1], expected, 0.12F) || !near(scrgb[2], expected, 0.12F)) {
      return fail("PQ 100-nit neutral patch scRGB mismatch");
    }

    if (!near(nits[0], 100.0F, 8.0F) || !near(nits[1], 100.0F, 8.0F) || !near(nits[2], 100.0F, 8.0F)) {
      return fail("PQ neutral patch absolute nits mismatch");
    }

    return EXIT_SUCCESS;
  }

  if (label_x == 12) {
    if (!near(nits[0], 450.0F, 40.0F) || !near(nits[1], 95.0F, 20.0F) || !near(nits[2], 75.0F, 18.0F)) {
      return fail("PQ colored patch absolute nits mismatch");
    }

    if (scrgb[0] <= scrgb[1] || scrgb[0] <= 0.5F) {
      return fail("PQ colored patch expected dominant red scRGB channel");
    }

    return EXIT_SUCCESS;
  }

  return EXIT_SUCCESS;
}

int test_limited_rgb48() {
  const auto deleter = [](AVFrame* frame) { av_frame_free(&frame); };

  const std::unique_ptr<AVFrame, decltype(deleter)> input(av_frame_alloc(), deleter), output(av_frame_alloc(), deleter);

  if (!input || !output) {
    return fail("limited RGB allocation");
  }

  input->format = output->format = AV_PIX_FMT_RGB48LE;
  input->width = kW;
  input->height = kH;

  output->width = kW + 4;
  output->height = kH + 2;

  input->colorspace = AVCOL_SPC_RGB;
  input->color_primaries = AVCOL_PRI_BT2020;
  input->color_trc = AVCOL_TRC_SMPTE2084;

  if (av_frame_get_buffer(input.get(), 32) < 0 || av_frame_get_buffer(output.get(), 32) < 0) {
    return fail("limited RGB buffers");
  }

  constexpr uint16_t codes[] = {4096, 32128, 60160, 0, 65535, 18112};
  constexpr uint16_t expanded[] = {0, 32768, 65535, 0, 65535, 16384};

  for (int y = 0; y < kH; ++y) {
    auto* row = reinterpret_cast<uint16_t*>(input->data[0] + y * input->linesize[0]);

    for (int i = 0; i < kW * 3; ++i) {
      row[i] = codes[i % 6];
    }
  }

  FormatConverter converter(kW, kH, output->width, output->height, AV_PIX_FMT_RGB48LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_RGB, AVCOL_RANGE_MPEG, ConversionFit::Native, NONE, SWS_BILINEAR, true);

  for (auto range : {AVCOL_RANGE_MPEG, AVCOL_RANGE_JPEG, AVCOL_RANGE_MPEG}) {
    input->color_range = range;
    converter(input.get(), output.get());
    hdr_metadata::validate_hdr_converted_frame("RGB test", *output);

    const auto* expected = range == AVCOL_RANGE_MPEG ? expanded : codes;

    for (int y = 0; y < output->height; ++y) {
      const auto* row = reinterpret_cast<const uint16_t*>(output->data[0] + y * output->linesize[0]);

      for (int i = 0; i < output->width * 3; ++i) {
        const bool content = y >= 1 && y <= kH && i >= 6 && i < 6 + kW * 3;
        if (row[i] != (content ? expected[i % 6] : 0)) {
          return fail("RGB range switch must expand limited codes once and preserve full-range samples and padding");
        }
      }
    }
  }

  // Gain follows range expansion and only affects the converted content.
  FormatConverter dim(kW, kH, output->width, output->height, AV_PIX_FMT_RGB48LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_RGB, AVCOL_RANGE_MPEG, ConversionFit::Native, NONE, SWS_BILINEAR, true, 0.5F);

  input->color_range = AVCOL_RANGE_MPEG;
  dim(input.get(), output.get());

  const auto* row = reinterpret_cast<const uint16_t*>(output->data[0] + output->linesize[0]);

  if (row[0] != 0 || row[6] != 0 || !near(hdr_color::pq_rgb48_full_range_sample_to_nits(row[8]), 5000.0F, 1.0F) ||
      !near(hdr_color::pq_rgb48_full_range_sample_to_nits(row[7]), 0.5F * hdr_color::pq_rgb48_full_range_sample_to_nits(32768), 0.02F)) {
    return fail("HDR gain must follow limited RGB expansion and keep black bars");
  }

  // Scaling a narrow-range 10-bit planar RGB source also needs expansion.
  // Allow one input code for swscale's intermediate bit-depth conversion.
  av_frame_unref(input.get());

  input->format = AV_PIX_FMT_GBRP10LE;
  input->width = kW;
  input->height = kH;
  input->color_range = AVCOL_RANGE_MPEG;
  input->colorspace = AVCOL_SPC_RGB;
  input->color_primaries = AVCOL_PRI_BT2020;
  input->color_trc = AVCOL_TRC_ARIB_STD_B67;

  if (av_frame_get_buffer(input.get(), 32) < 0) {
    return fail("limited GBR buffers");
  }

  constexpr uint16_t gbr[] = {502, 940, 64};

  for (int plane = 0; plane < 3; ++plane) {
    for (int y = 0; y < kH; ++y) {
      std::fill_n(reinterpret_cast<uint16_t*>(input->data[plane] + y * input->linesize[plane]), kW, gbr[plane]);
    }
  }

  FormatConverter stretch(kW, kH, output->width, output->height, AV_PIX_FMT_GBRP10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_RGB, AVCOL_RANGE_MPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
  stretch(input.get(), output.get());
  hdr_metadata::validate_hdr_converted_frame("GBR test", *output);

  for (int y = 0; y < output->height; ++y) {
    const auto* row = reinterpret_cast<const uint16_t*>(output->data[0] + y * output->linesize[0]);

    for (int i = 0; i < output->width * 3; ++i) {
      if (std::abs(row[i] - expanded[i % 3]) > 75) {
        return fail("stretched limited 10-bit GBR must cover the full RGB48 range");
      }
    }
  }

  return EXIT_SUCCESS;
}

int test_limited_sdr_display() {
  const auto deleter = [](AVFrame* frame) { av_frame_free(&frame); };

  const std::unique_ptr<AVFrame, decltype(deleter)> input(av_frame_alloc(), deleter), output(av_frame_alloc(), deleter);

  if (!input || !output) {
    return fail("SDR fixture allocation");
  }

  input->width = output->width = kW;
  input->height = output->height = kH;
  input->format = AV_PIX_FMT_YUV420P10LE;

  output->format = AV_PIX_FMT_RGB48LE;
  input->colorspace = AVCOL_SPC_BT709;
  input->color_primaries = AVCOL_PRI_BT709;
  input->color_trc = AVCOL_TRC_BT709;
  input->color_range = AVCOL_RANGE_MPEG;

  if (av_frame_get_buffer(input.get(), 32) < 0 || av_frame_get_buffer(output.get(), 32) < 0) {
    return fail("SDR fixture frame buffers");
  }

  for (int y = 0; y < kH; ++y) {
    auto* row = reinterpret_cast<uint16_t*>(input->data[0] + y * input->linesize[0]);

    for (int x = 0; x < kW; ++x) {
      row[x] = x < 4 ? 64 : (x < 12 ? 502 : 940);
    }
  }

  for (int plane = 1; plane <= 2; ++plane) {
    for (int y = 0; y < kH / 2; ++y) {
      std::fill_n(reinterpret_cast<uint16_t*>(input->data[plane] + y * input->linesize[plane]), kW / 2, 512);
    }
  }

  hdr_metadata::validate_hdr_filtered_frame("BT.709 test", *input);

  FormatConverter converter(kW, kH, kW, kH, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
  converter(input.get(), output.get());
  hdr_metadata::validate_hdr_converted_frame("BT.709 test", *output);

  if (output->color_trc != AVCOL_TRC_BT709 || output->color_primaries != AVCOL_PRI_BT709) {
    return fail("SDR conversion must preserve BT.709 tags");
  }

  const auto* row = reinterpret_cast<const uint16_t*>(output->data[0] + 3 * output->linesize[0]);

  const auto nits_at = [&](int x, float white) {
    const auto* px = row + x * 3;

    return hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(px[0], px[1], px[2], AVCOL_TRC_BT709, kRef, {white})[0] * kRef;
  };

  // swscale may leave roughly 1% headroom at nominal white in RGB48.
  if (!near(nits_at(2, 203.0F), 0.0F, 0.2F) || !near(nits_at(7, 203.0F), 38.46F, 0.5F) || !near(nits_at(7, 100.0F), 18.95F, 0.3F) || !near(nits_at(14, 203.0F), 203.0F, 2.5F)) {
    std::cerr << "SDR fixture nits: " << nits_at(2, 203.0F) << ", " << nits_at(7, 203.0F) << ", " << nits_at(7, 100.0F) << ", " << nits_at(14, 203.0F) << "\n";
    return fail("limited SDR black/midgray/white must map to the BT.1886 reference");
  }

  // Switch the same converter to 10-bit limited BT.2020 NCL. Y'=0.5,
  // Cb=-0.125 and Cr=0.125 give R'G'B'=(0.684325, 0.44915, 0.264825).
  const uint16_t ycc[] = {502, 400, 624};

  for (int plane = 0; plane < 3; ++plane) {
    const int subsample = plane == 0 ? 1 : 2;

    for (int y = 0; y < kH / subsample; ++y) {
      std::fill_n(reinterpret_cast<uint16_t*>(input->data[plane] + y * input->linesize[plane]), kW / subsample, ycc[plane]);
    }
  }

  input->colorspace = AVCOL_SPC_BT2020_NCL;
  input->color_primaries = AVCOL_PRI_BT2020;

  for (const auto transfer : {AVCOL_TRC_BT2020_10, AVCOL_TRC_BT2020_12, AVCOL_TRC_BT709}) {
    input->color_trc = transfer;

    hdr_metadata::validate_hdr_filtered_frame("Right", *input);
    converter(input.get(), output.get());
    hdr_metadata::validate_hdr_converted_frame("Right", *output);

    if (output->color_trc != transfer || output->color_primaries != AVCOL_PRI_BT2020 || output->colorspace != AVCOL_SPC_BT2020_NCL) {
      return fail("BT.2020 SDR conversion lost source tags");
    }

    const auto* px = reinterpret_cast<const uint16_t*>(output->data[0]);
    const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(px[0], px[1], px[2], output->color_trc, {}, output->color_primaries);

    if (!near(nits[0], 40.2374F, 0.5F) || !near(nits[1], 14.6467F, 0.25F) || !near(nits[2], 4.1219F, 0.15F)) {
      return fail("BT.2020 SDR must use the NCL matrix and preserve its primaries");
    }
  }

  return EXIT_SUCCESS;
}

int test_jpeg_matrix_srgb() {
  const auto deleter = [](AVFrame* frame) { av_frame_free(&frame); };

  const std::unique_ptr<AVFrame, decltype(deleter)> input(av_frame_alloc(), deleter), output(av_frame_alloc(), deleter);

  if (!input || !output) {
    return fail("JPEG fixture allocation");
  }

  input->width = output->width = kW;
  input->height = output->height = kH;
  input->format = AV_PIX_FMT_YUVJ444P;

  output->format = AV_PIX_FMT_RGB48LE;
  input->colorspace = AVCOL_SPC_BT470BG;
  input->color_primaries = AVCOL_PRI_BT709;
  input->color_trc = AVCOL_TRC_IEC61966_2_1;
  input->color_range = AVCOL_RANGE_JPEG;

  if (av_frame_get_buffer(input.get(), 32) < 0 || av_frame_get_buffer(output.get(), 32) < 0) {
    return fail("JPEG fixture frame buffers");
  }

  const uint8_t ycc[] = {128, 64, 192};

  for (int plane = 0; plane < 3; ++plane) {
    for (int y = 0; y < kH; ++y) {
      std::fill_n(input->data[plane] + y * input->linesize[plane], kW, ycc[plane]);
    }
  }

  hdr_metadata::validate_hdr_filtered_frame("JPEG test", *input);

  FormatConverter converter(kW, kH, kW, kH, AV_PIX_FMT_YUVJ444P, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT470BG, AVCOL_RANGE_JPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
  converter(input.get(), output.get());
  hdr_metadata::validate_hdr_converted_frame("JPEG test", *output);

  const auto* pixel = reinterpret_cast<const uint16_t*>(output->data[0]);

  // JFIF full-range BT.601 coefficients, before the sRGB display curve.
  if (output->color_trc != AVCOL_TRC_IEC61966_2_1 || !near(pixel[0] / 257.0F, 217.73F, 2.0F) || !near(pixel[1] / 257.0F, 104.32F, 2.0F) || !near(pixel[2] / 257.0F, 14.59F, 2.0F)) {
    return fail("JPEG should use the full-range 601 matrix and preserve the sRGB transfer");
  }

  return EXIT_SUCCESS;
}

int test_bt2111_main_bars_through_converter() {
  using namespace hdr_vectorscope;

  // BT.2111-2 main bars R, G, B, C, M, Y, quantized independently from
  // normalized R′G′B′ using BT.2020 NCL. HLG uses Y 64–940 / C 64–960;
  // PQ uses full-range Y and C centered at 512.
  constexpr uint16_t hlg_yuv[][3] = {{237, 418, 848}, {509, 270, 203}, {103, 848, 485}, {548, 606, 176}, {276, 754, 821}, {682, 176, 539}};
  constexpr uint16_t pq_yuv[][3] = {{156, 429, 809}, {402, 298, 239}, {35, 809, 488}, {437, 595, 215}, {191, 726, 785}, {558, 216, 536}};

  // The same PQ RGB signal as above, independently encoded with narrow Y/C ranges.
  constexpr uint16_t pq_narrow_yuv[][3] = {{197, 439, 772}, {408, 325, 273}, {94, 772, 491}, {438, 585, 252}, {228, 699, 751}, {542, 252, 533}};

  const struct {
    bool hlg;
    AVColorRange range;
    const uint16_t (*codes)[3];
  } fixtures[]{{true, AVCOL_RANGE_MPEG, hlg_yuv}, {false, AVCOL_RANGE_JPEG, pq_yuv}, {false, AVCOL_RANGE_MPEG, pq_narrow_yuv}};

  const auto deleter = [](AVFrame* frame) { av_frame_free(&frame); };

  const std::unique_ptr<AVFrame, decltype(deleter)> input(av_frame_alloc(), deleter), output(av_frame_alloc(), deleter);

  if (!input || !output) {
    return fail("BT.2111 fixture allocation");
  }

  input->width = output->width = kW;
  input->height = output->height = kH;
  input->format = AV_PIX_FMT_YUV444P10LE;

  output->format = AV_PIX_FMT_RGB48LE;
  input->color_primaries = AVCOL_PRI_BT2020;
  input->colorspace = AVCOL_SPC_BT2020_NCL;

  if (av_frame_get_buffer(input.get(), 32) < 0 || av_frame_get_buffer(output.get(), 32) < 0) {
    return fail("BT.2111 fixture buffers");
  }

  const auto horizon = hdr_luminance_waveform::shared_waveform_horizon(kW, kH, 0, 0, kW, kH);

  for (const auto& fixture : fixtures) {
    const bool hlg = fixture.hlg;
    input->color_trc = hlg ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084;

    const AVColorRange range = fixture.range;
    const AVColorRange wrong_range = range == AVCOL_RANGE_MPEG ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    const auto& targets = hlg ? bt2111_chromatic_bar_targets_hlg() : bt2111_chromatic_bar_targets_pq();

    FormatConverter converter(kW, kH, kW, kH, AV_PIX_FMT_YUV444P10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT2020_NCL, range, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);

    for (size_t i = 0; i < targets.size(); ++i) {
      for (int plane = 0; plane < 3; ++plane) {
        for (int y = 0; y < kH; ++y) {
          std::fill_n(reinterpret_cast<uint16_t*>(input->data[plane] + y * input->linesize[plane]), kW, fixture.codes[i][plane]);
        }
      }

      input->color_range = range;
      hdr_metadata::validate_hdr_filtered_frame("BT.2111 fixture", *input);
      converter(input.get(), output.get());

      hdr_metadata::validate_hdr_converted_frame("BT.2111 fixture", *output);

      if (output->color_trc != input->color_trc || output->color_primaries != AVCOL_PRI_BT2020) {
        return fail("BT.2111 fixture conversion must preserve transfer and primaries");
      }

      const auto target = targets[i];
      const int cb_bin = quantize_cb_cr_axis_to_bin(target.cb), cr_bin = quantize_cb_cr_axis_to_bin(target.cr);

      const auto plot = [&] {
        PaneVectorscope pane;
        accumulate_pane_vectorscope_optimized(*output, horizon, ConversionFit::Stretch, kW, kH, pane);

        return pane;
      };

      const auto near_reference = [&](const PaneVectorscope& pane) {
        if (pane.valid_total != kW * kH || pane.bins.empty()) {
          return false;
        }

        const auto peak = std::max_element(pane.bins.begin(), pane.bins.end());
        const int bin = static_cast<int>(peak - pane.bins.begin());

        // Ten-bit Y′CbCr quantization and swscale RGB rounding can shift by one bin.
        return *peak == pane.valid_total && std::abs(bin % kGridSize - cb_bin) <= 1 && std::abs(bin / kGridSize - cr_bin) <= 1;
      };

      const std::string label = std::string(hlg ? "BT.2111 HLG " : "BT.2111 PQ ") + target.name;

      if (!near_reference(plot())) {
        return fail(label + " reference bin after correctly tagged YUV conversion");
      }

      if ((hlg && i == 0) || (range == AVCOL_RANGE_JPEG && i == targets.size() - 1)) {
        // Keep the samples identical and lie about the range. Conversion still
        // emits valid RGB48, but chroma must no longer land near the reference.
        input->color_range = wrong_range;
        converter(input.get(), output.get());

        const auto wrong = plot();
        if (wrong.valid_total != kW * kH || near_reference(wrong)) {
          return fail(label + " wrong-range control should miss the reference bin");
        }
      }
    }
  }

  return EXIT_SUCCESS;
}

}  // namespace

int main() {
  hdr_color::ensure_pq_rgb48_lut_initialized();

  AVFrame* reference_rgb48 = av_frame_alloc();
  reference_rgb48->width = kW;
  reference_rgb48->height = kH;
  reference_rgb48->format = AV_PIX_FMT_RGB48LE;

  reference_rgb48->color_primaries = AVCOL_PRI_BT2020;
  reference_rgb48->color_trc = AVCOL_TRC_SMPTE2084;
  reference_rgb48->colorspace = AVCOL_SPC_BT2020_NCL;
  reference_rgb48->color_range = AVCOL_RANGE_JPEG;

  if (av_frame_get_buffer(reference_rgb48, 32) < 0) {
    return fail("reference buffer");
  }

  fill_solid_rect_rgb48(reference_rgb48, 0, 0, 4, 6, 0.0F, 0.0F, 0.0F);
  fill_solid_rect_rgb48(reference_rgb48, 5, 0, 9, 6, 100.0F, 100.0F, 100.0F);
  fill_solid_rect_rgb48(reference_rgb48, 10, 0, 15, 6, 450.0F, 95.0F, 75.0F);

  AVFrame* yuv_limited = av_frame_alloc();
  yuv_limited->width = kW;
  yuv_limited->height = kH;
  yuv_limited->format = AV_PIX_FMT_YUV420P10LE;

  if (av_image_alloc(yuv_limited->data, yuv_limited->linesize, kW, kH, AV_PIX_FMT_YUV420P10LE, 32) < 0) {
    return fail("yuv buffer");
  }

  if (!encode_rgb48_to_yuv420p10_mpeg(reference_rgb48, yuv_limited)) {
    return fail("RGB48 -> YUV420P10LE MPEG limited encode");
  }

  if (yuv_limited->color_range != AVCOL_RANGE_MPEG) {
    return fail("fixture YUV must be MPEG limited range");
  }

  if (yuv_limited->color_trc != AVCOL_TRC_SMPTE2084 || yuv_limited->colorspace != AVCOL_SPC_BT2020_NCL) {
    return fail("fixture YUV color metadata");
  }

  // Exercise the same input guard as the playback pipeline before conversion.
  try {
    hdr_metadata::validate_hdr_filtered_frame("fixture", *yuv_limited);
  } catch (const std::exception& e) {
    return fail(std::string("validate_hdr_filtered_frame: ") + e.what());
  }

  FormatConverter converter(kW, kH, kW, kH, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT2020_NCL, AVCOL_RANGE_MPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);

  AVFrame* dst = av_frame_alloc();
  if (av_image_alloc(dst->data, dst->linesize, kW, kH, AV_PIX_FMT_RGB48LE, 32) < 0) {
    return fail("dst buffer");
  }

  dst->width = kW;
  dst->height = kH;
  dst->format = AV_PIX_FMT_RGB48LE;

  converter(yuv_limited, dst);

  try {
    hdr_metadata::validate_hdr_converted_frame("fixture", *dst);
  } catch (const std::exception& e) {
    return fail(std::string("validate_hdr_converted_frame: ") + e.what());
  }

  if (dst->color_trc != AVCOL_TRC_SMPTE2084) {
    return fail("HDR conversion must preserve PQ transfer");
  }

  for (const int patch_x : {2, 7, 12}) {
    if (sample_patch(dst, patch_x) != EXIT_SUCCESS) {
      return EXIT_FAILURE;
    }
  }

  // Range lie: treating limited YUV as full must not reproduce neutrals.
  yuv_limited->color_range = AVCOL_RANGE_JPEG;

  FormatConverter wrong_range_converter(kW, kH, kW, kH, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_BT2020_NCL, AVCOL_RANGE_JPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true);
  AVFrame* wrong = av_frame_alloc();

  if (av_image_alloc(wrong->data, wrong->linesize, kW, kH, AV_PIX_FMT_RGB48LE, 32) < 0) {
    return fail("wrong dst buffer");
  }

  wrong->width = kW;
  wrong->height = kH;
  wrong->format = AV_PIX_FMT_RGB48LE;

  wrong_range_converter(yuv_limited, wrong);

  const auto wrong_scrgb = scrgb_at(wrong, 7, 3);
  const float expected_neutral = 100.0F / kRef;

  if (near(wrong_scrgb[0], expected_neutral, 0.08F)) {
    return fail("range metadata mismatch must not yield correct neutral scRGB");
  }

  av_frame_free(&reference_rgb48);
  av_freep(&yuv_limited->data[0]);
  av_frame_free(&yuv_limited);
  av_freep(&dst->data[0]);
  av_frame_free(&dst);
  av_freep(&wrong->data[0]);
  av_frame_free(&wrong);

  if (test_limited_rgb48() != EXIT_SUCCESS || test_limited_sdr_display() != EXIT_SUCCESS || test_jpeg_matrix_srgb() != EXIT_SUCCESS || test_bt2111_main_bars_through_converter() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_yuv_fixture: OK\n";
  return EXIT_SUCCESS;
}