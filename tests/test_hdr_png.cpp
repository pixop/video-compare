#include "png_saver.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>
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
const std::array<uint16_t, kWordsPerRow * kHeight> kExpected{
    {0, 1, 65535, 255, 256, 32767, 32768, 0x5a10, 0x5a1f, 13, 65534, 111, 257, 4096, 65408, 500, 33001, 97}};

void verify_png(const std::string& path, AVColorTransferCharacteristic trc, AVColorPrimaries primaries) {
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
    const bool srgb_chunk = n == 1 && trc == AVCOL_TRC_IEC61966_2_1 && std::memcmp(bytes.data() + i + 4, "sRGB", 4) == 0;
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
  check(frame->width == kWidth && frame->height == kHeight && frame->format == AV_PIX_FMT_RGB48BE && frame->color_trc == trc &&
            frame->color_primaries == primaries && frame->color_range == AVCOL_RANGE_JPEG,
        "Decoded HDR metadata");
  for (int y = 0; y < kHeight; ++y) {
    for (int x = 0; x < kWordsPerRow; ++x) {
      check(AV_RB16(frame->data[0] + y * frame->linesize[0] + x * 2) == kExpected[y * kWordsPerRow + x], "HDR sample changed in PNG roundtrip");
    }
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
    for (const auto primaries : {AVCOL_PRI_BT470BG, AVCOL_PRI_SMPTE170M}) {
      TempFile file;
      frame.color_trc = AVCOL_TRC_SMPTE170M;
      frame.color_primaries = primaries;
      PngSaver::save_native_color(&frame, file.path);
      verify_png(file.path, frame.color_trc, primaries);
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
    std::puts("test_hdr_png: OK");
    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}
