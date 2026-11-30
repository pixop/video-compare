#include "png_saver.h"
#include "hdr_color.h"
#include <cstring>
#include <fstream>
#include <limits>
extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/intreadwrite.h>
#include <libswscale/swscale.h>
}

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

namespace {
bool is_supported_native_color(const AVFrame& frame) {
  const bool sdr = hdr_color::is_sdr_comparison_transfer(frame.color_trc) &&
                   (frame.color_primaries == AVCOL_PRI_BT709 ||
                    (frame.color_trc != AVCOL_TRC_IEC61966_2_1 && hdr_color::is_bt601_primaries(frame.color_primaries)));
  const bool bt2020_hdr = frame.color_primaries == AVCOL_PRI_BT2020 &&
                         (frame.color_trc == AVCOL_TRC_SMPTE2084 || frame.color_trc == AVCOL_TRC_ARIB_STD_B67);
  return frame.format == AV_PIX_FMT_RGB48LE && frame.color_range == AVCOL_RANGE_JPEG && (sdr || bt2020_hdr);
}

bool has_expected_color_tag(const AVPacket& packet, const AVColorPrimaries primaries, const AVColorTransferCharacteristic trc) {
  // PNG signature, then chunks: big-endian length, 4-byte type, data, CRC.
  const uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
  if (packet.size < 8 || std::memcmp(packet.data, signature, 8) != 0) {
    return false;
  }
  const auto* chunk = packet.data + 8;
  size_t remaining = static_cast<size_t>(packet.size) - 8;
  while (remaining >= 12) {
    const uint32_t length = AV_RB32(chunk);
    if (length > remaining - 12 || std::memcmp(chunk + 4, "IDAT", 4) == 0) {
      return false;
    }
    if (std::memcmp(chunk + 4, "sRGB", 4) == 0) {
      return length == 1 && chunk[8] <= 3 && primaries == AVCOL_PRI_BT709 && trc == AVCOL_TRC_IEC61966_2_1;
    }
    if (std::memcmp(chunk + 4, "cICP", 4) == 0) {
      return length == 4 && chunk[8] == primaries && chunk[9] == trc && chunk[10] == 0 && chunk[11] == 1;
    }
    const size_t chunk_size = 12 + static_cast<size_t>(length);
    chunk += chunk_size;
    remaining -= chunk_size;
  }
  return false;
}
}  // namespace

void PngSaver::save(const AVFrame* frame, const std::string& filename) {
  try {
    // use FFmpeg PNG encoder if available in this libavcodec build, as it is faster and generally produces smaller files than stb
    save_with_ffmpeg(frame, filename, false);
  } catch (const PngSaver::EncodingException& e) {
    // fall back on stb implementation
    save_with_stb(frame, filename);
  }
}

void PngSaver::save_native_color(const AVFrame* frame, const std::string& filename) {
  if (!is_supported_native_color(*frame)) {
    throw EncodingException("Native-color PNG requires full-range RGB48 with BT.601/BT.709 SDR, sRGB, or BT.2020 PQ/HLG tags");
  }
  // stb can write the pixels but cannot write the color tags.
  save_with_ffmpeg(frame, filename, true);
}

AVFrame* PngSaver::concatenate_as_pq(const AVFrame& left, const AVFrame& right, const float sdr_white_nits) {
  if (!is_supported_native_color(left) || !is_supported_native_color(right) ||
      !left.data[0] || !right.data[0] || left.width <= 0 || right.width <= 0 ||
      left.height <= 0 || left.height != right.height || left.width > std::numeric_limits<int>::max() - right.width) {
    throw EncodingException("Cannot concatenate these native-color RGB48 cutouts");
  }

  const auto free_frame = [](AVFrame* frame) { av_frame_free(&frame); };
  std::unique_ptr<AVFrame, decltype(free_frame)> result(av_frame_alloc(), free_frame);
  if (!result) {
    throw EncodingException("Could not allocate the combined HDR cutout");
  }
  result->width = left.width + right.width;
  result->height = left.height;
  result->format = AV_PIX_FMT_RGB48LE;
  result->colorspace = AVCOL_SPC_RGB;
  result->color_range = AVCOL_RANGE_JPEG;
  result->color_primaries = AVCOL_PRI_BT2020;
  result->color_trc = AVCOL_TRC_SMPTE2084;
  if (av_frame_get_buffer(result.get(), 0) < 0) {
    throw EncodingException("Could not allocate pixels for the combined HDR cutout");
  }

  const auto copy_pane = [&](const AVFrame& pane, const int x_offset) {
    constexpr int bytes_per_pixel = 6;
    for (int y = 0; y < pane.height; ++y) {
      const auto* in = pane.data[0] + static_cast<ptrdiff_t>(y) * pane.linesize[0];
      auto* out = result->data[0] + static_cast<ptrdiff_t>(y) * result->linesize[0] + static_cast<ptrdiff_t>(x_offset) * bytes_per_pixel;
      if (pane.color_trc == AVCOL_TRC_SMPTE2084) {
        // Already full-range BT.2020 PQ: preserve every code value.
        std::memcpy(out, in, static_cast<size_t>(pane.width) * bytes_per_pixel);
        continue;
      }
      for (int x = 0; x < pane.width; ++x, in += bytes_per_pixel, out += bytes_per_pixel) {
        const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(AV_RL16(in), AV_RL16(in + 2), AV_RL16(in + 4), pane.color_trc,
                                                                          hdr_color::kHlgReferencePeakNits, sdr_white_nits, pane.color_primaries);
        const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
        AV_WL16(out, pq[0]);
        AV_WL16(out + 2, pq[1]);
        AV_WL16(out + 4, pq[2]);
      }
    }
  };
  copy_pane(left, 0);
  copy_pane(right, left.width);
  return result.release();
}

void PngSaver::save_with_ffmpeg(const AVFrame* frame, const std::string& filename, const bool tagged) {
  const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
  if (!codec) {
    throw EncodingException("Codec not found");
  }

  const AVFrame* frame_to_save = frame;

  // Convert AV_PIX_FMT_RGB48LE to AV_PIX_FMT_RGB48BE
  AVFramePtr converted_frame(nullptr);

  if (frame->format == AV_PIX_FMT_RGB48LE) {
    converted_frame.reset(convert(frame, AV_PIX_FMT_RGB48BE));
    if (tagged) {
      // Only byte order changes. The PNG stores full-range RGB, not YCbCr.
      converted_frame->colorspace = AVCOL_SPC_RGB;
      converted_frame->color_range = frame->color_range;
      converted_frame->color_primaries = frame->color_primaries;
      converted_frame->color_trc = frame->color_trc;
    }
    frame_to_save = converted_frame.get();
  }

  AVCodecContextPtr codec_ctx(avcodec_alloc_context3(codec));
  if (!codec_ctx) {
    throw EncodingException("Could not allocate video codec context");
  }

  codec_ctx->width = frame_to_save->width;
  codec_ctx->height = frame_to_save->height;
  codec_ctx->pix_fmt = static_cast<enum AVPixelFormat>(frame_to_save->format);
  codec_ctx->time_base = {1, 25};
  if (tagged) {
    codec_ctx->colorspace = frame_to_save->colorspace;
    codec_ctx->color_range = frame_to_save->color_range;
    codec_ctx->color_primaries = frame_to_save->color_primaries;
    codec_ctx->color_trc = frame_to_save->color_trc;
  }

  if (avcodec_open2(codec_ctx.get(), codec, nullptr) < 0) {
    throw EncodingException("Could not open codec");
  }

  AVPacketPtr packet(av_packet_alloc());
  if (!packet) {
    throw EncodingException("Could not allocate packet");
  }

  if (avcodec_send_frame(codec_ctx.get(), frame_to_save) < 0) {
    throw EncodingException("Error sending a frame for encoding");
  }

  if (avcodec_receive_packet(codec_ctx.get(), packet.get()) < 0) {
    throw EncodingException("Error during encoding");
  }

  if (tagged && !has_expected_color_tag(*packet, frame_to_save->color_primaries, frame_to_save->color_trc)) {
    throw EncodingException("The FFmpeg PNG encoder did not produce the required color tags");
  }

  try {
    std::ofstream file(filename, std::ios::out | std::ios::binary);
    if (!file.is_open()) {
      throw IOException("Could not open file: " + filename);
    }
    file.write(reinterpret_cast<const char*>(packet->data), packet->size);
    file.close();
    if (!file) {
      throw IOException("Could not finish writing file: " + filename);
    }
  } catch (const std::ios_base::failure& e) {
    throw IOException("IO error while writing file " + filename + ": " + e.what());
  }
}

void PngSaver::save_with_stb(const AVFrame* frame, const std::string& filename) {
  if (frame->format == AV_PIX_FMT_RGB24) {
    if (stbi_write_png(filename.c_str(), frame->width, frame->height, 3, frame->data[0], frame->linesize[0]) == 0) {
      throw IOException("Error while writing PNG via stb: " + filename);
    }
  } else if (frame->format == AV_PIX_FMT_RGB48LE) {
    if (stbi_write_png_16(filename.c_str(), frame->width, frame->height, 3, frame->data[0], frame->linesize[0]) == 0) {
      throw IOException("Error while writing PNG via stb: " + filename);
    }
  } else {
    throw EncodingException("Pixel format not supported by stb");
  }
}

AVFrame* PngSaver::convert(const AVFrame* frame, const AVPixelFormat output_format) {
  struct SwsContext* sws_ctx = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format), frame->width, frame->height, output_format, SWS_BILINEAR, nullptr, nullptr, nullptr);

  if (!sws_ctx) {
    throw EncodingException("Could not initialize the conversion context");
  }

  AVFrame* converted_frame = av_frame_alloc();
  if (!converted_frame) {
    sws_freeContext(sws_ctx);
    throw EncodingException("Could not allocate converted frame");
  }

  converted_frame->format = output_format;
  converted_frame->width = frame->width;
  converted_frame->height = frame->height;
  AVFramePtr result(converted_frame);
  if (av_image_alloc(result->data, result->linesize, result->width, result->height, output_format, 32) < 0) {
    sws_freeContext(sws_ctx);
    throw EncodingException("Could not allocate pixels for PNG conversion");
  }

  const int rows = sws_scale(sws_ctx, frame->data, frame->linesize, 0, frame->height, result->data, result->linesize);
  sws_freeContext(sws_ctx);
  if (rows != result->height) {
    throw EncodingException("Could not convert all PNG rows");
  }
  return result.release();
}
