#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "demuxer.h"
#include "ffmpeg.h"
#include "video_decoder.h"

namespace {

void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(EXIT_FAILURE);
  }
}

// The generated frame contains eight black/white vertical stripes encoding
// its source frame number. Check picture identity independently of PTS.
int frame_number(const AVFrame* frame) {
  int number = 0;

  for (int bit = 0; bit < 8; ++bit) {
    if (frame->data[0][frame->height / 2 * frame->linesize[0] + bit * 16 + 8] > 128) {
      number |= 1 << bit;
    }
  }

  return number;
}

int decode_first_frame(Demuxer& demuxer, VideoDecoder& decoder, bool after_seek) {
  AVPacket packet{};
  AVFrame* frame = av_frame_alloc();
  require(frame != nullptr, "allocate frame");

  bool first_packet = true;
  int number = -1;

  while (demuxer(packet)) {
    if (packet.stream_index == demuxer.video_stream_index()) {
      if (first_packet && after_seek) {
        require((packet.flags & AV_PKT_FLAG_KEY) != 0, "seek must start on a video key packet");
      }

      first_packet = false;
      require(decoder.send(&packet), "submit video packet");

      if (decoder.receive(frame, &demuxer)) {
        number = frame_number(frame);

        const int64_t relative_pts = av_rescale_q(frame->pts, demuxer.time_base(), AV_R_MICROSECONDS) - demuxer.video_start_time();
        require(std::llabs(relative_pts - number * 40000LL) <= 1000, "decoded picture number disagrees with presentation timestamp");

        av_packet_unref(&packet);
        break;
      }
    }

    av_packet_unref(&packet);
  }

  av_frame_free(&frame);

  require(number >= 0, "no decoded frame after seek");

  return number;
}

void test_missing_timestamps(const std::string& path) {
  Demuxer demuxer(Side::Left(), "", path, nullptr, nullptr);
  VideoDecoder decoder(Side::Left(), "", "", demuxer.video_codec_parameters(), UNSET_PEAK_LUMINANCE, nullptr, nullptr);
  AVPacket packet{};

  AVFrame* frame = av_frame_alloc();
  require(frame != nullptr, "allocate frame");

  int decoded = 0;

  // Model an elementary stream. Cross the second keyframe of the marked
  // clip and check that its synthetic clock keeps advancing through it.
  while (decoded < 60 && demuxer(packet)) {
    if (packet.stream_index == demuxer.video_stream_index()) {
      packet.pts = packet.dts = AV_NOPTS_VALUE;
      require(decoder.send(&packet), "send video packet without timestamps");

      while (decoder.receive(frame, &demuxer)) {
        require(frame_number(frame) == decoded, "unexpected picture without timestamps");
        require(av_rescale_q(frame->pts, demuxer.time_base(), AV_R_MICROSECONDS) == decoded * 40000, "missing timestamps reset at keyframe");

        ++decoded;

        av_frame_unref(frame);
      }
    }

    av_packet_unref(&packet);
  }

  av_frame_free(&frame);

  require(decoded >= 60, "missing the second keyframe");

  std::printf("PASS %s: missing timestamps through picture %d\n", path.c_str(), decoded - 1);
}

void test_still_rewind(const std::string& path) {
  Demuxer demuxer(Side::Left(), "", path, nullptr, nullptr);
  AVPacket packet{};

  // The decoder can reach EOF before the first display update. A startup
  // seek then targets zero, followed by a backward rewind during recovery.
  require(demuxer(packet), "read the still image");
  const int size = packet.size;
  const int64_t pts = packet.pts;
  av_packet_unref(&packet);

  for (const bool backward : {false, true}) {
    require(!demuxer(packet), "expected EOF after the still image");
    require(demuxer.seek(0, backward), "seek back to the still image");
    require(demuxer(packet) && packet.size == size && packet.pts == pts, "reread the complete still image");
    av_packet_unref(&packet);
  }

  std::puts("PASS still image can be read again after EOF");
}

void test_file(const std::string& path) {
  Demuxer demuxer(Side::Left(), "", path, nullptr, nullptr);
  VideoDecoder decoder(Side::Left(), "", "", demuxer.video_codec_parameters(), UNSET_PEAK_LUMINANCE, nullptr, nullptr);
  const double origin = demuxer.video_start_time() * AV_TIME_TO_SEC;

  // The ten seconds of video start after the audio in all three containers.
  require(std::abs(demuxer.duration() - 10 * AV_TIME_BASE) < 5000, "video duration includes the audio lead-in");
  require(decode_first_frame(demuxer, decoder, false) == 0, "unexpected first picture");

  // Non-keyframe targets, both directions, repeated seeks, and the final GOP.
  int last_gop_picture = -1;

  for (const double target : {3.3, 6.7, 2.4, 8.8, 0.0, 9.95}) {
    const bool backward = true;
    require(demuxer.seek(static_cast<float>(origin + target), backward), "backward seek");

    decoder.flush();
    require(decoder.next_pts() == AV_NOPTS_VALUE, "flush retained stale timestamp extrapolation");

    const int landed = decode_first_frame(demuxer, decoder, true);
    require(landed / 25.0 <= target + 0.005 && landed / 25.0 >= target - 2.01, "backward seek missed preceding GOP");

    last_gop_picture = landed;
    std::printf("PASS %s: target=%.3f picture=%d\n", path.c_str(), target, landed);
  }

  require(demuxer.seek(static_cast<float>(origin + 3.3), false), "forward seek");

  decoder.flush();
  const int landed = decode_first_frame(demuxer, decoder, true);
  require(landed / 25.0 >= 3.3 - 0.005 && landed / 25.0 <= 5.31, "forward seek missed following GOP");

  // A keyframe's DTS precedes its PTS. An exact forward seek must not
  // skip that keyframe merely because the timestamp search uses DTS.
  require(demuxer.seek(static_cast<float>(origin + landed / 25.0), false), "forward seek to an exact keyframe");

  decoder.flush();
  require(decode_first_frame(demuxer, decoder, true) == landed, "forward seek skipped the target keyframe");
  require(!demuxer.seek(static_cast<float>(origin + 9.95), false), "forward seek after final random-access point must fail");
  require(demuxer.seek(static_cast<float>(origin + 9.95), true), "recover from failed forward seek");

  decoder.flush();
  require(decode_first_frame(demuxer, decoder, true) == last_gop_picture, "last GOP remains accessible after failed seek");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 1) {
    std::puts("SKIP seek decoder tests (requires generated media; run make integration)");
    return EXIT_SUCCESS;
  }

  if (argc == 3 && std::string(argv[1]) == "--still") {
    test_still_rewind(argv[2]);
    return EXIT_SUCCESS;
  }

  for (int i = 1; i < argc; ++i) {
    test_file(argv[i]);
    test_missing_timestamps(argv[i]);
  }

  return EXIT_SUCCESS;
}
