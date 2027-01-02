#include <iostream>
#include <stdexcept>
#include "display_readout.h"

extern "C" {
#include <libavutil/intreadwrite.h>
}

namespace {

void check(bool condition, const std::string& actual) {
  if (!condition) {
    throw std::runtime_error("unexpected readout: " + actual);
  }
}

// Put the pixel at (1,1) with four bytes of row padding.
struct Input {
  AVFrame frame{};
  uint8_t bytes[32]{};

  Input(AVColorTransferCharacteristic transfer, AVColorPrimaries primaries, AVColorSpace matrix) {
    frame.format = AV_PIX_FMT_RGB48LE;
    frame.width = frame.height = 2;
    frame.linesize[0] = 16;
    frame.data[0] = bytes;
    frame.color_trc = transfer;
    frame.color_primaries = primaries;
    frame.colorspace = matrix;
  }

  void set(int r, int g, int b) {
    AV_WL16(bytes + 22, r);
    AV_WL16(bytes + 24, g);
    AV_WL16(bytes + 26, b);
  }
};

void test_pixels() {
  Input sdr(AVCOL_TRC_BT709, AVCOL_PRI_BT709, AVCOL_SPC_BT709);
  Input pq(AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, AVCOL_SPC_BT2020_NCL);

  sdr.set(22191, 25052, 30422);
  pq.set(18878, 19551, 21862);

  auto line = display_readout::hdr_pixels(&sdr.frame, &pq.frame, 1, 1, "[ 268, 565]", "[ 268, 299]", {});
  check(line == "Left:  [ 268, 565], RGB(22191,25052,30422), YUV(24831,35781,31091), 9.84 nits - Right: [ 268, 299], RGB(18878,19551,21862), YUV(19511,34017,32339), 9.83 nits  ΔY(+0.01 nits)", line);

  sdr.set(65535, 65535, 65535);
  pq.set(0, 0, 0);

  line = display_readout::hdr_pixels(&pq.frame, &sdr.frame, 1, 1, "[   1,   1]", "[   1,   1]", {{}, {203}});
  check(line == "Left:  [   1,   1], RGB(    0,    0,    0), YUV(    0,32768,32768), 0.00 nits - Right: [   1,   1], RGB(65535,65535,65535), YUV(65535,32768,32768), 203.00 nits  ΔY(-203.00 nits)", line);

  line = display_readout::hdr_pixels(nullptr, &pq.frame, 1, 1, "[padding]", "[   1,   1]", {});
  check(line == "Left:  [padding] - Right: [   1,   1], RGB(    0,    0,    0), YUV(    0,32768,32768), 0.00 nits", line);

  Input hlg(AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020, AVCOL_SPC_BT2020_NCL);
  hlg.set(49151, 49151, 49151);

  line = display_readout::hdr_pixels(&hlg.frame, &sdr.frame, 1, 1, "[L]", "[R]", {{100, hdr_color::HlgReference(600)}, {203}});
  check(line.find("YUV(49151,32768,32768), 137.95 nits") != std::string::npos && line.find("203.00 nits  ΔY(-65.05 nits)") != std::string::npos, line);

  sdr.frame.color_trc = AVCOL_TRC_UNSPECIFIED;
  line = display_readout::hdr_pixels(&sdr.frame, &pq.frame, 1, 1, "[L]", "[R]", {});
  check(line.find("YUV(n/a)") != std::string::npos && line.find("ΔY") == std::string::npos, line);
}

void test_matrices() {
  Input input(AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020, AVCOL_SPC_RGB);

  const auto expect_yuv = [&](const std::string& expected) {
    const auto line = display_readout::hdr_pixels(&input.frame, nullptr, 1, 1, "[L]", "[padding]", {});
    check(line.find(expected) != std::string::npos && line.find("ΔY") == std::string::npos, line);
  };

  input.set(65535, 0, 0);
  expect_yuv("YUV(17216,23617,65535)");

  input.set(0, 0, 65535);
  expect_yuv("YUV( 3886,65535,30133)");

  input.set(65535, 65535, 0);
  expect_yuv("YUV(61649,    0,35403)");

  input.set(12345, 34567, 54321);
  expect_yuv("YUV(29901,45748,20863)");

  input.frame.color_trc = AVCOL_TRC_BT709;
  expect_yuv("YUV(29901,45748,20863)");

  input.frame.color_trc = AVCOL_TRC_BT2020_10;
  input.frame.colorspace = AVCOL_SPC_BT2020_NCL;
  expect_yuv("YUV(29901,45748,20863)");

  input.frame.colorspace = AVCOL_SPC_RGB;
  input.frame.color_trc = AVCOL_TRC_SMPTE170M;
  input.frame.color_primaries = AVCOL_PRI_SMPTE170M;
  expect_yuv("YUV(30175,46395,20051)");

  input.frame.colorspace = AVCOL_SPC_BT709;
  expect_yuv("YUV(31269,45191,20751)");

  // JPEG can carry BT.709 primaries and a BT.601 matrix.
  input.frame.color_trc = AVCOL_TRC_IEC61966_2_1;
  input.frame.color_primaries = AVCOL_PRI_BT709;
  input.frame.colorspace = AVCOL_SPC_BT470BG;

  expect_yuv("YUV(30175,46395,20051)");
}

void test_metric_crops() {
  for (const auto format : {AV_PIX_FMT_RGB24, AV_PIX_FMT_RGB48LE}) {
    const auto release = [](AVFrame* frame) { av_frame_free(&frame); };

    std::unique_ptr<AVFrame, decltype(release)> source(av_frame_alloc(), release);
    check(source != nullptr, "frame allocation");

    source->format = format;
    source->width = source->height = 8;
    check(av_frame_get_buffer(source.get(), 32) == 0, "frame buffer allocation");

    auto* pixel = source->data[0] + 3 * source->linesize[0] + 2 * (format == AV_PIX_FMT_RGB24 ? 3 : 6);
    *pixel = 123;

    SDL_Rect effective{};
    const SDL_Rect expected{2, 3, 6, 5};

    for (int i = 0; i < 2; ++i) {
      const auto crop = display_readout::crop_rgb_frame(source.get(), {2, 3, 9, 6}, effective);
      check(SDL_RectsEqual(&effective, &expected) && crop->width == 6 && crop->height == 5, "clipped metrics ROI");
      check(crop->data[0] == pixel && *pixel == 123 && !av_frame_is_writable(source.get()), "shared crop");
    }

    check(av_frame_is_writable(source.get()) && *pixel == 123, "original frame after repeated crops");
  }
}

void test_metrics() {
  AVFrame left{}, right{};
  left.pts = 1234000;
  right.pts = 5678000;

  hdr_luminance_metrics::PqLuminanceCompareResult scores;
  scores.ok = true;
  scores.psnr = "21.865";
  scores.ssim = "0.87949";
  scores.sample_width = 1200;
  scores.sample_height = 800;

  const SDL_Rect full{0, 0, 2400, 1600}, crop{10, 20, 1200, 800};
  const std::string base = "Metrics: [00:00:01.234|00:00:05.678] PSNR(21.865), SSIM(0.87949), VMAF(";

  auto line = display_readout::metrics(&left, &right, full, full.w, full.h, scores);
  check(line == base + "n/a)  [PQ luminance]", line);

  line = display_readout::metrics(&left, &right, crop, full.w, full.h, scores);
  check(line == base + "n/a)  (10,20)-(1209,819)  [PQ luminance]", line);

  line = display_readout::metrics(&left, &right, crop, full.w, full.h, scores.psnr, scores.ssim, "94.81");
  check(line == base + "94.81)  (10,20)-(1209,819)", line);
}

}  // namespace

int main() {
  try {
    test_pixels();
    test_matrices();
    test_metric_crops();
    test_metrics();

    std::cout << "test_display_readout: OK\n";
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
}
