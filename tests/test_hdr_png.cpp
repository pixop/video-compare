#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>
#include "format_converter.h"
#include "hdr_color.h"
#include "png_saver.h"
extern "C" {
#include <libavutil/intreadwrite.h>
}

namespace {
void check(bool ok, const char* description) {
  if (!ok) {
    throw std::runtime_error(description);
  }
}

struct TempFile {
  const std::string path{"tests/.hdr-png-" + std::to_string(std::random_device{}()) + ".png"};

  ~TempFile() { std::remove(path.c_str()); }
};

constexpr int kWidth = 3;
constexpr int kHeight = 2;
constexpr int kWordsPerRow = kWidth * 3;
const std::array<uint16_t, kWordsPerRow * kHeight> kExpected{{0, 1, 65535, 255, 256, 32767, 32768, 0x5a10, 0x5a1f, 13, 65534, 111, 257, 4096, 65408, 500, 33001, 97}};

void verify_png(const std::string& path, AVColorTransferCharacteristic trc, AVColorPrimaries primaries, const std::array<uint16_t, kWordsPerRow * kHeight>& expected = kExpected) {
  std::ifstream input(path, std::ios::binary);
  const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  check(bytes.size() > 33 && bytes[24] == 16 && bytes[25] == 2, "Expected 16-bit RGB PNG");

  const std::array<uint8_t, 8> expected_cicp{{'c', 'I', 'C', 'P', static_cast<uint8_t>(primaries), static_cast<uint8_t>(trc), 0, 1}};
  bool tagged = false;

  for (size_t i = 8; i + 12 <= bytes.size();) {
    const auto n = AV_RB32(bytes.data() + i);
    check(n <= bytes.size() - i - 12, "PNG chunk length");

    if (std::memcmp(bytes.data() + i + 4, "IDAT", 4) == 0) {
      break;
    }

    const bool srgb_chunk = n == 1 && primaries == AVCOL_PRI_BT709 && trc == AVCOL_TRC_IEC61966_2_1 && std::memcmp(bytes.data() + i + 4, "sRGB", 4) == 0;

    if (srgb_chunk || (n == 4 && std::memcmp(bytes.data() + i + 4, expected_cicp.data(), expected_cicp.size()) == 0)) {
      tagged = true;
    }

    i += 12 + n;
  }

  check(tagged, "Expected correct PNG color identification");

  auto free_codec = [](AVCodecContext* p) { avcodec_free_context(&p); };
  auto free_packet = [](AVPacket* p) { av_packet_free(&p); };
  auto free_frame = [](AVFrame* p) { av_frame_free(&p); };

  const auto* png = avcodec_find_decoder(AV_CODEC_ID_PNG);
  check(png != nullptr, "PNG decoder unavailable");

  const std::unique_ptr<AVCodecContext, decltype(free_codec)> codec(avcodec_alloc_context3(png), free_codec);
  const std::unique_ptr<AVPacket, decltype(free_packet)> packet(av_packet_alloc(), free_packet);
  const std::unique_ptr<AVFrame, decltype(free_frame)> frame(av_frame_alloc(), free_frame);

  check(codec && packet && frame, "Allocate PNG decoder resources");
  check(avcodec_open2(codec.get(), png, nullptr) >= 0 && av_new_packet(packet.get(), static_cast<int>(bytes.size())) >= 0, "Open PNG decoder");

  std::memcpy(packet->data, bytes.data(), bytes.size());
  check(avcodec_send_packet(codec.get(), packet.get()) >= 0 && avcodec_receive_frame(codec.get(), frame.get()) >= 0, "Decode HDR PNG");
  check(frame->width == kWidth && frame->height == kHeight && frame->format == AV_PIX_FMT_RGB48BE && frame->color_trc == trc && frame->color_primaries == primaries && frame->color_range == AVCOL_RANGE_JPEG, "Decoded HDR metadata");

  for (int y = 0; y < kHeight; ++y) {
    for (int x = 0; x < kWordsPerRow; ++x) {
      check(AV_RB16(frame->data[0] + y * frame->linesize[0] + x * 2) == expected[y * kWordsPerRow + x], "HDR sample changed in PNG roundtrip");
    }
  }
}

void test_input_gain(AVFrame& input) {
  input.colorspace = AVCOL_SPC_RGB;

  const auto free_frame = [](AVFrame* frame) { av_frame_free(&frame); };

  const std::unique_ptr<AVFrame, decltype(free_frame)> converted(av_frame_alloc(), free_frame);
  check(converted != nullptr, "Allocate gained frame");

  converted->width = kWidth;
  converted->height = kHeight;
  converted->format = AV_PIX_FMT_RGB48LE;

  check(av_frame_get_buffer(converted.get(), 32) >= 0, "Allocate gained frame pixels");

  for (const float gain : {1.0F, 2.03F, 0.5F}) {
    FormatConverter converter(kWidth, kHeight, kWidth, kHeight, AV_PIX_FMT_RGB48LE, AV_PIX_FMT_RGB48LE, AVCOL_SPC_RGB, AVCOL_RANGE_JPEG, ConversionFit::Stretch, NONE, SWS_BILINEAR, true, gain);

    // Reuse a converter across changes in transfer, just as when filters retag a frame.
    for (const auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_BT709, AVCOL_TRC_IEC61966_2_1, AVCOL_TRC_SMPTE2084}) {
      input.color_trc = trc;
      input.color_primaries = hdr_color::is_sdr_comparison_transfer(trc) ? AVCOL_PRI_BT709 : AVCOL_PRI_BT2020;

      converter(&input, converted.get());

      auto expected = kExpected;

      if (gain != 1.0F) {
        const auto table = hdr_color::make_rgb48_gain_lut(trc, gain);

        for (auto& sample : expected) {
          sample = (*table)[sample];
        }
      }

      TempFile file;
      PngSaver::save_native_color(converted.get(), file.path);
      verify_png(file.path, trc, input.color_primaries, expected);
    }
  }
}

void test_mixed_cutout() {
  constexpr int pitch = 32;
  std::array<uint8_t, pitch * kHeight> left_pixels{}, right_pixels{};
  AVFrame left{}, right{};
  left.width = 1;
  left.height = right.height = kHeight;

  right.width = 2;
  left.format = right.format = AV_PIX_FMT_RGB48LE;
  left.color_range = right.color_range = AVCOL_RANGE_JPEG;
  left.color_primaries = AVCOL_PRI_BT709;
  left.color_trc = AVCOL_TRC_BT709;

  right.color_primaries = AVCOL_PRI_BT2020;
  right.color_trc = AVCOL_TRC_SMPTE2084;
  left.data[0] = left_pixels.data();
  right.data[0] = right_pixels.data();
  left.linesize[0] = right.linesize[0] = pitch;

  for (int y = 0; y < kHeight; ++y) {
    for (int c = 0; c < 3; ++c) {
      AV_WL16(left_pixels.data() + y * pitch + c * 2, y == 0 ? 65535 : 0);
    }

    for (int c = 0; c < 6; ++c) {
      AV_WL16(right_pixels.data() + y * pitch + c * 2, kExpected[y * kWordsPerRow + 3 + c]);
    }
  }

  const auto free_frame = [](AVFrame* frame) { av_frame_free(&frame); };

  const std::unique_ptr<AVFrame, decltype(free_frame)> concat(PngSaver::concatenate_as_pq(left, right, {{203}, {}}), free_frame);
  check(
      concat->width == kWidth && concat->height == kHeight && concat->color_primaries == AVCOL_PRI_BT2020 && concat->color_trc == AVCOL_TRC_SMPTE2084 && concat->colorspace == AVCOL_SPC_RGB && concat->color_range == AVCOL_RANGE_JPEG,
      "Combined PNG canvas and tags");

  auto expected = kExpected;

  for (int c = 0; c < 3; ++c) {
    const auto white = AV_RL16(concat->data[0] + c * 2);
    check(std::fabs(hdr_color::pq_rgb48_full_range_sample_to_nits(white) - 203.0F) < 1.0F, "Combined PNG SDR reference white");

    expected[c] = white;
    expected[kWordsPerRow + c] = 0;
  }

  TempFile file;
  PngSaver::save_native_color(concat.get(), file.path);
  verify_png(file.path, AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, expected);

  // Two cuts of the same SDR frame can have different reference whites.
  const std::unique_ptr<AVFrame, decltype(free_frame)> two_whites(PngSaver::concatenate_as_pq(left, left, {{100}, {203}}), free_frame);
  const auto* row = two_whites->data[0];
  check(std::fabs(hdr_color::pq_rgb48_full_range_sample_to_nits(AV_RL16(row)) - 100) < 0.1F && AV_RL16(row + 6) == expected[0], "Combined PNG per-side SDR whites");

  // HLG at 75% should approximately match 203-nit SDR white in the combined PQ image.
  right.color_trc = AVCOL_TRC_ARIB_STD_B67;

  for (int c = 0; c < 3; ++c) {
    AV_WL16(right_pixels.data() + c * 2, 49151);
  }

  const std::unique_ptr<AVFrame, decltype(free_frame)> hlg_concat(PngSaver::concatenate_as_pq(left, right, {{203}, {}}), free_frame);
  const std::unique_ptr<AVFrame, decltype(free_frame)> at_600(PngSaver::concatenate_as_pq(left, right, {{203}, {100, hdr_color::HlgReference(600)}}), free_frame);

  for (int c = 0; c < 3; ++c) {
    const auto sample = AV_RL16(hlg_concat->data[0] + (3 + c) * 2);
    check(std::abs(int(sample) - 38060) <= 1, "Combined PNG HLG reference white");

    const auto adjusted = AV_RL16(at_600->data[0] + (3 + c) * 2);
    check(std::abs(int(adjusted) - 35435) <= 1, "Combined PNG HLG peak override");
    check(AV_RL16(at_600->data[0] + c * 2) == expected[c], "HLG peak changed SDR cutout");
  }

  // Decimal vectors in hlg_pq.tsv, outside the 400-2000 nit gamma range.
  left.color_trc = AVCOL_TRC_ARIB_STD_B67;
  left.color_primaries = AVCOL_PRI_BT2020;

  const uint16_t rgb[] = {65535, 0, 0, 8192, 32768, 61440};
  const uint16_t pq[] = {34661, 0, 0, 17764, 33934, 48837};

  for (int c = 0; c < 3; ++c) {
    AV_WL16(left_pixels.data() + c * 2, rgb[c]);
    AV_WL16(right_pixels.data() + c * 2, rgb[c + 3]);
  }

  const hdr_color::ReferencePair levels{{100, hdr_color::HlgReference(100)}, {100, hdr_color::HlgReference(4000)}};

  const std::unique_ptr<AVFrame, decltype(free_frame)> pair(PngSaver::concatenate_as_pq(left, right, levels), free_frame);

  for (int i = 0; i < 6; ++i) {
    check(std::abs(int(AV_RL16(pair->data[0] + i * 2)) - pq[i]) <= 1, "combined PNG shared HLG luminance gain");
  }

  // Encode the same RGB codes as Display P3 at 100 nits and linear BT.2020
  // at 203 nits. P3 red has a negative BT.2020 blue component before PQ.
  left.color_trc = AVCOL_TRC_IEC61966_2_1;
  left.color_primaries = AVCOL_PRI_SMPTE432;
  right.color_trc = AVCOL_TRC_LINEAR;

  const uint16_t wide_pq[] = {31457, 15834, 0, 24764, 33395, 37614};
  const std::unique_ptr<AVFrame, decltype(free_frame)> wide(PngSaver::concatenate_as_pq(left, right, {{100}, {203}}), free_frame);

  for (int i = 0; i < 6; ++i) {
    check(std::abs(int(AV_RL16(wide->data[0] + i * 2)) - wide_pq[i]) <= 1, "combined PNG P3 and linear BT.2020");
  }
}

}  // namespace

int main() {
  try {
    std::array<uint8_t, 64> input{};

    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWordsPerRow; ++x) {
        AV_WL16(input.data() + y * 32 + x * 2, kExpected[y * kWordsPerRow + x]);
      }
    }

    AVFrame frame{};
    frame.width = kWidth;
    frame.height = kHeight;
    frame.format = AV_PIX_FMT_RGB48LE;

    frame.colorspace = AVCOL_SPC_BT2020_NCL;
    frame.color_range = AVCOL_RANGE_JPEG;
    frame.color_primaries = AVCOL_PRI_BT2020;

    frame.data[0] = input.data();
    frame.linesize[0] = 32;

    for (const auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67, AVCOL_TRC_BT709, AVCOL_TRC_IEC61966_2_1}) {
      TempFile file;

      frame.color_trc = trc;

      // A composited HDR screenshot is RGB, not a YUV source converted to RGB.
      frame.colorspace = trc == AVCOL_TRC_SMPTE2084 ? AVCOL_SPC_RGB : AVCOL_SPC_BT2020_NCL;
      frame.color_primaries = (trc == AVCOL_TRC_BT709 || trc == AVCOL_TRC_IEC61966_2_1) ? AVCOL_PRI_BT709 : AVCOL_PRI_BT2020;

      PngSaver::save_native_color(&frame, file.path);
      verify_png(file.path, trc, frame.color_primaries);
    }

    const std::pair<AVColorTransferCharacteristic, AVColorPrimaries> sdr[] = {
        {AVCOL_TRC_SMPTE170M, AVCOL_PRI_BT470BG},
        {AVCOL_TRC_SMPTE170M, AVCOL_PRI_SMPTE170M},
        {AVCOL_TRC_BT2020_10, AVCOL_PRI_BT2020},
        {AVCOL_TRC_BT2020_12, AVCOL_PRI_BT2020},
        {AVCOL_TRC_BT709, AVCOL_PRI_BT2020},
        {AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709},
        {AVCOL_TRC_LINEAR, AVCOL_PRI_SMPTE432},
        {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_SMPTE432},
    };

    for (const auto& tags : sdr) {
      TempFile file;

      frame.color_trc = tags.first;
      frame.color_primaries = tags.second;
      frame.colorspace = AVCOL_SPC_RGB;

      PngSaver::save_native_color(&frame, file.path);
      verify_png(file.path, frame.color_trc, frame.color_primaries);
    }

    {
      TempFile file;

      frame.color_trc = AVCOL_TRC_UNSPECIFIED;
      bool rejected = false;

      try {
        PngSaver::save_native_color(&frame, file.path);
      } catch (const PngSaver::EncodingException&) {
        rejected = true;
      }

      check(rejected && !std::ifstream(file.path).good(), "Missing HDR tags must not write an SDR PNG");
    }

    test_input_gain(frame);
    test_mixed_cutout();
    std::puts("test_hdr_png: OK");

    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}
