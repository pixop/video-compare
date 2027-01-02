#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
extern "C" {
#include <libavutil/intreadwrite.h>
}
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include "fipc_fixture.h"
#include "frame_metadata.h"
#include "metrics_export.h"
#include "metrics_history.h"
#include "metrics_output.h"
#include "pixvqa/fipc.hpp"
#include "pixvqa_client.h"
#include "pixvqa_picture.h"
#include "video_frame_buffer_pool.h"

namespace {
using namespace pixvqa_ipc;
using namespace std::chrono;
using Clock = steady_clock;
using std::string;

void expect(bool ok, const string& message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

string line() {
  string value;
  expect(bool(std::getline(std::cin, value)), "unexpected EOF");

  return value;
}

void emit(const string& value) {
  std::cout << value << std::endl;
}

int hang() {
  SDL_Delay(30000);
  return 3;
}

string payload(size_t n) {
  string bytes(n, '\0');
  if (n) {
    expect(bool(std::cin.read(&bytes[0], static_cast<std::streamsize>(n))), "truncated frame");
  }

  return bytes;
}

// Replay the same exchange as the worker tests. Change just one field
// or record at a time to exercise validation without a second encoder.
int replay(const string& mode) {
  for (const auto& row : fixture::transcript()) {
    string data = row.substr(2);

    if (row.front() == '>') {
      const auto request = fipc::parse(line());

      if (request.op == "QUIT") {
        return 0;
      }

      const auto expected = fipc::parse(data);
      expect(request.op == expected.op && request.fields == expected.fields, "wrong " + expected.op + " request");
      continue;
    }

    if (row.front() == '#') {
      expect(payload(data.size() / 2) == string(data.size() / 2, '\0'), "wrong RGB24 data");
      continue;
    }

    const auto replace = [&](const char* scenario, const string& before, const string& after) {
      const auto pos = data.find(before);

      if (mode == scenario && pos != string::npos) {
        data.replace(pos, before.size(), after);
      }
    };

    replace("old", "minor=5", "minor=4");
    replace("future", "minor=5", "minor=6");
    replace("limits", "max-side=8192", "max-side=0");
    replace("bad-flags", "flags=sdr,hdr,perfect", "flags=sdr,hdr,mystery");
    replace("bad-preset", "sdr=psnr,", "sdr=missing,");
    replace("bad-option", "default=32", "default=3");
    replace("bad-choices", "choices=32,native", "choices=32,,native");
    replace("bad-bounds", "lower=30", "lower=60");

    if (mode == "duplicate" && data.find("METRIC name=psnr ") != string::npos) {
      emit(data);
    }

    if (data == "FIPC/3 ENDINFO") {
      if (mode == "empty") {
        return 0;
      }

      emit(data);

      if (mode.compare(0, 3, "seq") != 0) {
        return 1;
      }

      continue;
    }

    replace("seq-schedule", "step=1", "step=0");
    replace("seq-next", "next=none", "next=left");
    replace("seq-count", "samples=2", "samples=1");
    replace("seq-range", "qcs-reason=none lower=30", "qcs-reason=none lower=31");
    replace("seq-index", "index=1 metric=psnr", "index=0 metric=psnr");
    replace("seq-worst", "worst-index=0", "worst-index=1");
    replace("seq-qcs", "qcs=100", "qcs=101");
    replace("seq-qcs-count", "qcs=100 qcs-reason=none", "qcs=none qcs-reason=need-two-samples");
    replace("seq-qcs-applicable", "qcs=100 qcs-reason=none", "qcs=none qcs-reason=not-applicable");
    replace("seq-end-index", "index=0 metric=xpsnr", "index=1 metric=xpsnr");
    replace("seq-end-metric", "index=0 metric=xpsnr", "index=0 metric=psnr");
    replace("seq-phase", "index=0 metric=psnr", "index=0 metric=xpsnr");

    if (mode == "seq-end-partial" && data.find("SCORE id=1 index=1 metric=xpsnr") != string::npos) {
      data = "FIPC/3 ERROR id=1 index=1 metric=xpsnr side=pair reason=evaluation-failed";
    }

    if (data.find("SCORE id=1 index=0 metric=psnr") != string::npos) {
      if (mode == "seq-missing") {
        continue;
      }

      if (mode == "seq-extra") {
        emit(data);
      }
    }

    if ((mode == "seq-plan" && data.find(" PLAN ") != string::npos) || (mode == "seq-summary" && data.find(" SUMMARY ") != string::npos)) {
      emit(data);
    }

    emit(data);
  }

  return 0;
}

void model(const fipc::Record& request, const string& name, const string& mode, bool warm) {
  const string device = mode == "nr-cuda" ? "cuda" : mode.compare(0, 6, "nr-mps") == 0 ? "mps" : "cpu";
  const auto fallback = mode == "nr-mps-fallback" ? "cpu" : "none";

  string line = "FIPC/3 MODEL id=" + request.get("id") + " metric=" + name + " device=" + device + " warm=" + (warm ? "yes" : "no") + " fallback=" + fallback + " revision=" + string(40, 'a') + " rss=1024 allocated=256 reserved=512";

  if (mode == "nr-digest") {
    line += " hash-checkpoint=123";
  } else if (mode == "nr-metadata") {
    line += " uint-weight=42 text-weight=duplicate";
  } else if (mode == "nr-reserved") {
    line += " text-device=cpu";
  }

  if (mode == "nr-duplicate-load") {
    emit(line);
  }

  emit(line);
}

void sequence_job(const fipc::Record& begin, const string& mode) {
  const auto id = " id=" + begin.get("id");
  const auto key = id + " metric=" + begin.get("metrics") + " side=right";
  const bool delayed = mode.compare(0, 3, "sv-") == 0;
  const bool native = delayed && begin.get("count") == "8";
  const bool failed = mode == "sv-failed";

  if (mode == "nr-mos-start" && id == " id=1") {
    SDL_Delay(200);
  }

  if (native) {
    expect(begin.get("opt-simplevqa-step") == "native" && begin.get("qcs") == "off", "missing sampling options");
  } else if (!delayed) {
    expect(begin.get("opt-cvqa-interval") == "0.04" && begin.get("right-height") == "1440", "lost sample interval or source height");
  }

  const auto sampling = native ? "native step=1 offset=0 minimum=8 window=32" : delayed ? "fixed step=32 offset=0 minimum=1 window=32" : "interval step=1 offset=0 minimum=2 window=0";

  emit("FIPC/3 PLAN" + key + " input=rgb effective=bt709 experimental=no sampling=" + sampling);
  emit("FIPC/3 ACCEPT" + id + " next=right");

  const auto count = begin.integer("count");
  uint64_t span = 0;

  for (uint64_t i = 0; i <= count; ++i) {
    const auto request = fipc::parse(line());
    const auto index = std::to_string(i);

    if (request.op == "CANCEL") {
      emit("FIPC/3 DONE" + id + " count=" + index + " span-us=" + std::to_string(span) + " status=cancelled");
      return;
    }

    if (i == count) {
      expect(request.op == "END", "missing sequence end");
      break;
    }

    expect(request.get("left-bytes") == "0" && request.get("right-bytes") == "12", "wrong independent crop");
    payload(12);

    span += request.integer("duration");

    if (!delayed) {
      if (mode == "nr-mos-cancel" && i == 1 && id == " id=1") {
        SDL_Delay(200);
      }

      emit("FIPC/3 SCORE" + key + " index=" + index + " value=7.5 raw=0.5");
    }

    emit("FIPC/3 ACK" + id + " index=" + index + " next=" + (i + 1 == count ? "none" : "right"));
  }

  if (mode == "nr-mos-finish" && id == " id=1") {
    SDL_Delay(200);
  }

  const auto summary = "FIPC/3 SUMMARY" + key;

  if (delayed) {
    for (int i = 0; i < (native ? 8 : 2); ++i) {
      const auto index = std::to_string(native ? i : i * (mode == "sv-index" ? 33 : 32));

      if (failed) {
        emit("FIPC/3 ERROR" + key + " index=" + index + " reason=out-of-memory");
      } else {
        const auto value = native ? "2.75" : mode == "sv-nan" ? "nan" : i ? "2.25" : "4.25";
        emit("FIPC/3 SCORE" + key + " index=" + index + " value=" + value);
      }
    }

    if (failed) {
      emit(summary + " samples=0 excluded=2 value=none raw=none reason=out-of-memory minimum=none worst-index=none qcs=none qcs-reason=out-of-memory lower=1 upper=5");
    } else if (native) {
      emit(summary + " samples=" + (mode == "sv-count" ? "7" : "8") + " excluded=0 value=2.75 raw=none reason=none minimum=2.75 worst-index=0 qcs=none qcs-reason=disabled lower=1 upper=5");
    } else {
      emit(summary + " samples=2 excluded=0 value=" + (mode == "sv-mean" ? "3.75" : "3.25") + " raw=none reason=none minimum=2.25 worst-index=32 qcs=56.25 qcs-reason=none lower=1 upper=5");
    }
  } else {
    string mos = mode == "nr-mos-height" ? " mos-height=720" : " mos-height=1440";

    if (mode == "nr-mos-unavailable") {
      mos += " estimated-mos=none mos-method=none mos-version=none mos-reason=calibration-unavailable";
    } else if (mode != "nr-mos-missing") {
      mos += string(" estimated-mos=") + (mode == "nr-mos-range" ? "6" : "3.25") + " mos-method=" + (mode == "nr-mos-method" ? "none" : "interpolated") + " mos-version=fixture mos-reason=none";
    }

    emit(summary + " samples=2 excluded=0 value=7.5 raw=0.5 reason=none minimum=7.5 worst-index=0 qcs=75 qcs-reason=none lower=0 upper=10" + mos);
  }

  emit("FIPC/3 DONE" + id + " count=" + std::to_string(count) + " span-us=" + std::to_string(span) + (failed ? " status=partial" : " status=ok"));
}

int worker() {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif

  const char* scenario = std::getenv("PIXVQA_TEST_SCENARIO");
  expect(scenario != nullptr, "missing test scenario");

  const string mode = scenario;

  if (mode == "quiet" || mode == "verbose") {
    std::cerr << "Test worker " << mode << std::endl;
  }

  if (mode == "silent") {
    return hang();
  }

  if (mode == "oversized") {
    emit(string(5000, 'x'));
    return 0;
  }

  if (!replay(mode)) {
    return 0;
  }

  int serial = 0;
  bool warm = false;

  for (;;) {
    const auto begin = fipc::parse(line());

    if (begin.op == "QUIT") {
      return mode == "ignore-quit" ? hang() : 0;
    }

    if (begin.op == "PRELOAD") {
      if (mode == "nr-stall") {
        return hang();
      }

      begin.check("PRELOAD", {"id", "metric", "nr-sides", "device", "threads"});
      model(begin, begin.get("metric"), mode, false);
      warm = true;
      continue;
    }

    expect(begin.op == "BEGIN", "expected BEGIN");

    const auto id = " id=" + begin.get("id");
    const auto& name = begin.get("metrics");
    const auto& sides = begin.get("nr-sides");
    const bool independent = sides != "none";
    const bool preview = mode == "preview";

    if (independent) {
      model(begin, name, mode, warm);
      warm = true;

      if (begin.get("mode") != "frame") {
        sequence_job(begin, mode);
        continue;
      }
    }

    const auto key = (mode == "wrong-id" ? " id=42" : id) + " metric=" + (mode == "wrong-plan" ? "ssim" : name);

    if (mode == "skip") {
      emit("FIPC/3 SKIP" + key + " side=pair reason=unsupported-device hint=Try_the_CPU retry=none");
      emit("FIPC/3 DONE" + id + " count=0 span-us=0 status=unavailable");
      continue;
    }

    const std::vector<string> inputs = sides == "both" ? std::vector<string>{"left", "right"} : std::vector<string>{independent ? sides : "pair"};

    for (const auto& side : inputs) {
      const auto sampling = mode == "nr-mismatch" && side == "right" ? "other" : "frame";
      emit("FIPC/3 PLAN" + key + " side=" + side + " input=rgb effective=" + (independent || preview ? "pq" : "bt709") + " experimental=no sampling=" + sampling + " step=1 offset=0 minimum=1 window=0");
    }

    emit("FIPC/3 ACCEPT" + id + " next=" + sides);

    if (mode == "stall") {
      return hang();
    }

    if (mode == "exit") {
      return 0;
    }

    const auto frame = fipc::parse(line());

    for (const string side : {"left", "right"}) {
      const auto bytes = payload(frame.integer(side + "-bytes"));

      if (preview) {
        expect(begin.get("format") == "rgb48le" && begin.get("roi") == "0:0:320:180" && bytes.size() == 320 * 180 * 6, "wrong preview geometry");
        const auto expected = begin.get(side + "-trc") == "pq" ? 38060 : 49151;

        for (size_t i = 0; i < bytes.size(); i += 2) {
          expect(AV_RL16(bytes.data() + i) == expected, "display leaked into RGB48");
        }
      } else if (independent) {
        const auto expected = side == "left" ? 5 * 5 * 6 : 7 * 3 * 6;
        expect(bytes.size() == (sides == side || sides == "both" ? expected : 0u), "wrong independent crop");
      } else if (mode == "golden") {
        const uint8_t sample[] = {0, 10, 13, 26, 255, 128, 4, 5, 6, 7, 8, 9};
        expect(bytes.size() == sizeof(sample) && !std::memcmp(bytes.data(), sample, sizeof(sample)), "wrong RGB24 crop");
      }
    }

    if (mode == "inference") {
      return hang();
    }

    if (mode == "playback") {
      SDL_Delay(250);
    }

    const bool failed = mode == "error" || mode == "error-none" || mode == "nr-oom";

    for (const auto& side : inputs) {
      const auto target = key + " side=" + side + (mode == "wrong-index" ? " index=1" : " index=0");

      if (failed && side != "right") {
        emit("FIPC/3 ERROR" + target + " reason=" + (independent ? "out-of-memory" : mode == "error" ? "evaluation-failed" : "none"));
        continue;
      }

      string value;
      if (preview) {
        value = begin.get("left") == "right-2" ? "2 clamp=none" : "1 clamp=none";
      } else if (independent) {
        value = side == "left" ? "10.13" : "7.4";

        if (mode != "nr-missing") {
          value += mode == "nr-nan" ? " raw=nan" : " raw=-0.05";
        }

        if (mode == "nr-memory") {
          value += " rss=1024 allocated=256 reserved=0";
        }
      } else {
        value = mode == "nan" ? "nan" : mode == "negative" ? "-1" : std::to_string(++serial);
      }

      emit("FIPC/3 SCORE" + target + " value=" + value);

      if (mode == "nr-duplicate") {
        emit("FIPC/3 SCORE" + target + " value=" + value);
      }
    }

    emit("FIPC/3 ACK" + id + " index=0 next=none");

    expect(line() == "FIPC/3 END" + id + " count=1", "expected END");

    const auto status = failed ? "partial" : mode == "bad-done" ? "cancelled" : "ok";
    const auto span = frame.get("pts") == "unknown" || frame.get("duration") == "0" ? "unknown" : frame.get("duration");

    emit("FIPC/3 DONE" + id + " count=1 span-us=" + span + " status=" + status);

    if (mode == "exit-after-job") {
      return 0;
    }
  }
}

void scenario(const char* mode) {
  expect(SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "PIXVQA_TEST_SCENARIO", mode, true), SDL_GetError());
}

Result wait_result(Client& client, int timeout_ms = 5000) {
  Result result;

  const auto deadline = Clock::now() + milliseconds(timeout_ms);

  while (!client.poll(result)) {
    expect(Clock::now() < deadline, "result timed out");

    SDL_Delay(1);
  }

  return result;
}

void submit(Client& client, int side = 32, bool test_invalid = false) {
  VideoFrameBufferPool pool;
  AVFrame* ref = av_frame_alloc();
  AVFrame* test = av_frame_alloc();

  const uint8_t sample[] = {0, 10, 13, 26, 255, 128, 4, 5, 6, 7, 8, 9};

  for (auto* frame : {ref, test}) {
    pool.allocate(frame, side + 2, side + 2, AV_PIX_FMT_RGB24);
    frame->width = frame->height = side + 2;
    frame->format = AV_PIX_FMT_RGB24;
    std::memset(frame->buf[0]->data, frame == ref ? 80 : 90, frame->buf[0]->size);

    for (int y = 0; y < side; ++y) {
      auto* line = frame->data[0] + (y + 1) * frame->linesize[0] + 3;

      if (side == 2) {
        std::memcpy(line, sample + 6 * y, 6);
      } else {
        std::memset(line, 30 + y % 100, side * 3);
      }
    }

    frame->pts = frame == ref ? -123 : 7000;
    FrameMetadata::set_filter_generation(frame, frame == ref ? 3 : 4);
  }

  const FrameContext context{{1, 1, side, side}, 1, true, 40000};
  Error error;

  if (test_invalid) {
    ref->format = AV_PIX_FMT_RGB48LE;
    expect(!client.submit(ref, test, context, error), "accepted RGB48");

    ref->format = AV_PIX_FMT_RGB24;

    auto bad = context;
    bad.region.x = 4;
    expect(!client.submit(ref, test, bad, error), "accepted invalid ROI");

    const auto saved = ref->buf[0]->size;
    ref->buf[0]->size = 3;
    expect(!client.submit(ref, test, context, error), "accepted undersized buffer");

    ref->buf[0]->size = saved;
  }

  if (!client.submit(ref, test, context, error)) {
    throw std::runtime_error("submit failed: " + error.detail);
  }

  expect(!client.submit(ref, test, context, error) && error.detail.find("pending") != string::npos, "missing busy feedback");

  av_frame_free(&ref);
  av_frame_free(&test);

  // Retire the entire pool before consuming any results.
}

Result success(Client& client) {
  auto result = wait_result(client);
  expect(result.error.empty(), "unexpected failure: " + result.error.detail);
  expect(result.left_key == "-123:3" && result.right_key == "7000:4" && result.context.swapped && result.context.right_index == 1, "lost attribution");

  return result;
}

void submit_golden48(Client& client) {
  VideoFrameBufferPool pool;
  AVFrame* ref = av_frame_alloc();
  AVFrame* test = av_frame_alloc();

  const uint8_t sample[] = {0, 0, 0, 0, 0, 0, 1, 0, 10, 0, 13, 0, 255, 255, 255, 255, 255, 255, 0, 0, 0, 0, 0, 0, 26, 0, 255, 0, 128, 0, 255, 255, 255, 255, 255, 255};

  for (auto* f : {ref, test}) {
    pool.allocate(f, 7, 5, AV_PIX_FMT_RGB48LE);
    f->format = AV_PIX_FMT_RGB48LE;
    f->width = 7;
    f->height = 5;

    f->color_range = AVCOL_RANGE_JPEG;
    f->color_primaries = AVCOL_PRI_BT2020;
    f->color_trc = f == ref ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084;
    f->colorspace = f == ref ? AVCOL_SPC_BT2020_NCL : AVCOL_SPC_RGB;

    std::memset(f->buf[0]->data, f == ref ? 0xcd : 0x7f, f->buf[0]->size);

    std::memcpy(f->data[0] + f->linesize[0] + 12, sample + (f == ref ? 0 : 18), 18);
    f->pts = f == ref ? -123 : 7000;

    FrameMetadata::set_filter_generation(f, f == ref ? 3 : 4);
    FrameMetadata::set_original_dimensions(f, f == ref ? 5 : 7, f == ref ? 5 : 3);
  }

  AVFrame source{};
  source.format = AV_PIX_FMT_YUV420P10LE;
  source.color_range = AVCOL_RANGE_MPEG;

  FrameMetadata::set_conversion_source(ref, &source);

  FrameContext context{{2, 1, 3, 1}, 1, true, 40000};
  context.fit = ConversionFit::Native;
  context.left_settings = {2, {203, hdr_color::HlgReference(10000)}};
  context.right_settings.gain = 0.5F;

  Error error;
  auto bad = context;
  bad.region.x = 0;

  expect(!client.submit(ref, test, bad, error), "accepted canvas bars");

  const int pitch = ref->linesize[0];
  ref->linesize[0] = 41;
  expect(!client.submit(ref, test, context, error), "short RGB48 pitch");

  ref->linesize[0] = pitch;

  if (!client.submit(ref, test, context, error)) {
    throw std::runtime_error(error.detail);
  }

  av_frame_free(&ref);
  av_frame_free(&test);
}

void check_golden48(const string& path) {
  Client client(metrics::parse({"psnr,pu21-psnr,pu21-ssim"}, {}, {}, {path}));
  submit_golden48(client);

  const auto reply = success(client);
  expect(reply.scores.size() == 3 && reply.scores[0].unavailable == "different-sample-domains" && reply.scores[1].perfect && reply.scores[1].clamp == "both" && reply.scores[2].unavailable == "requires-11x11", "mixed-domain golden scores");
  expect(reply.left.active.str() == "1:0:5:5" && reply.right.active.str() == "0:1:7:3" && reply.left.nr.str() == reply.left.active.str() && reply.right.nr.str() == reply.right.active.str(), "paired and independent content geometry");
}

void check_levels(const string& path) {
  VideoFrameBufferPool pool;
  AVFrame* hlg = av_frame_alloc();
  AVFrame* pq = av_frame_alloc();

  for (auto* f : {hlg, pq}) {
    pool.allocate(f, 23, 21, AV_PIX_FMT_RGB48LE);
    f->format = AV_PIX_FMT_RGB48LE;
    f->width = 23;
    f->height = 21;
    f->color_range = AVCOL_RANGE_JPEG;
    f->color_primaries = AVCOL_PRI_BT2020;
    f->color_trc = f == hlg ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084;

    FrameMetadata::set_original_dimensions(f, f == hlg ? 19 : 23, f == hlg ? 21 : 19);
    std::memset(f->buf[0]->data, f == hlg ? 0xaa : 0x55, f->buf[0]->size);

    for (int y = 2; y < 19; ++y) {
      auto* line = f->data[0] + y * f->linesize[0] + 3 * 6;

      for (int k = 0; k < 17 * 3; ++k) {
        AV_WL16(line + k * 2, f == hlg ? 49151 : 38060);
      }
    }
  }

  Client client(metrics::parse({"auto"}, {"roi=visible"}, {}, {path}));

  // Computed independently using the Decimal HLG oracle and PU21 formula.
  size_t rendition = 0;

  for (const auto& test : {std::make_pair(600, 19.77565752), std::make_pair(4000, 10.95649080), std::make_pair(100, 6.82784492)}) {
    ++rendition;

    for (const bool swap : {false, true}) {
      FrameContext ctx{{3, 2, 17, 17}, rendition, swap, 40000};
      ctx.fit = ConversionFit::Native;
      ctx.left_visible = {0, 2, 20, 19};
      ctx.right_visible = {3, 0, 19, 20};

      auto& settings = swap ? ctx.right_settings : ctx.left_settings;
      settings.levels.hlg = hdr_color::HlgReference(static_cast<float>(test.first));
      settings.gain = swap ? 2 : 1;  // already baked in

      Error error;
      if (!client.submit(swap ? pq : hlg, swap ? hlg : pq, ctx, error)) {
        throw std::runtime_error(error.detail);
      }

      ctx.right_index = 0;
      settings.levels.hlg = hdr_color::HlgReference(1000);

      auto result = wait_result(client);
      expect(result.error.empty() && result.context.right_index == rendition, "lost settings: " + result.error.detail);
      expect(result.left.nr.str() == (swap ? "0:2:20:18" : "2:2:18:19") && result.right.nr.str() == (swap ? "3:0:18:20" : "3:1:19:19"), "independent visible crops");
      expect(
          result.scores.size() == 4 && result.scores[3].metric.name == "vmaf" && result.scores[0].metric.name == "pu21-psnr" && std::abs(result.scores[0].value - test.second) < 0.00001 && result.scores[0].clamp == "none",
          "incorrect post-gain HLG/PQ result");
    }
  }

  for (auto* f : {hlg, pq}) {
    f->color_trc = AVCOL_TRC_BT709;
    f->color_primaries = AVCOL_PRI_BT709;
  }

  FrameContext ctx{{3, 2, 17, 17}, 0, false, 40000};
  ctx.left_settings.levels.sdr_white_nits = 203;

  Error error;
  if (!client.submit(hlg, pq, ctx, error)) {
    throw std::runtime_error(error.detail);
  }

  const auto sdr = wait_result(client);
  expect(sdr.error.empty() && sdr.scores.size() == 4 && sdr.scores[0].metric.name == "psnr" && sdr.scores[0].value > 0 && sdr.left.white == 203 && sdr.right.white == 100, "SDR RGB48 was treated as HDR");

  av_frame_free(&hlg);
  av_frame_free(&pq);
}

void check_sequence(const string& path, bool real) {
  VideoFrameBufferPool pool;
  AVFrame* a = av_frame_alloc();
  AVFrame* b = av_frame_alloc();

  for (auto* frame : {a, b}) {
    pool.allocate(frame, 2, 2, AV_PIX_FMT_RGB24);
    frame->width = frame->height = 2;
    frame->format = AV_PIX_FMT_RGB24;
    std::memset(frame->buf[0]->data, 0, frame->buf[0]->size);
    frame->pts = frame == a ? 0 : 40000;

    FrameMetadata::set_filter_generation(frame, 0);
  }

  FrameContext ctx{{0, 0, 2, 2}};
  ctx.mode = Mode::Buffer;
  ctx.rate = {25, 1, 1};

  const PairView p{a, a, 0, 40000, 0}, q{b, b, 40000, 40000, 0};
  const auto options = metrics::parse({"psnr,xpsnr"}, {"device=cpu:threads=1"}, {}, {path});
  Error error;

  // Finalize only after a catch-up replacement. A held source frame
  // can be valid at more than one comparison instant.
  metrics::History history;
  history.advance(1);
  history.finalize(a, a, 0, 40000, 0, ctx.rate);

  history.advance(2);
  history.finalize(b, a, 40000, 40000, 300, ctx.rate);
  history.finalize(b, a, 40000, 40000, 300, ctx.rate);
  history.displayed(1);

  expect(history.oldest() == 1 && history.newest() == 2 && history.displayed() == 1, "duplicate or lost comparison");

  metrics::Window window{history, [&](size_t i) { return std::make_pair(i == 0 ? b : a, a); }};

  PairView view;
  expect(window.read(2, true, view) && view.left == a && view.right == b && view.shift == 300, "lost held frame or swap");

  FrameMetadata::set_filter_generation(a, 2);
  expect(!window.read(2, false, view), "slot alone established alignment");

  FrameMetadata::set_filter_generation(a, 0);
  history.advance(2);
  expect(!window.read(1, false, view), "accepted an evicted slot");

  history.clear();
  expect(!window.read(2, false, view) && !history.displayed(), "history survived seek");

  for (const auto* mode : {"seq-end", "seq-end-index", "seq-end-metric", "seq-end-partial"}) {
    const bool success = string(mode) == "seq-end";
    if (real && !success) {
      continue;
    }

    if (!real) {
      scenario(mode);
    }

    Client deferred(metrics::parse({"psnr,xpsnr"}, {"device=cpu:threads=1"}, {}, {path}));
    expect(deferred.sequence({p, q}, ctx, error), "deferred exchange submit failed");

    const auto result = wait_result(deferred);

    if (!success) {
      expect(!result.error.empty() && result.scores.empty(), "accepted invalid delayed score");
      continue;
    }

    expect(result.error.empty() && result.scores.size() == 2, "wrong deferred exchange " + result.error.detail);

    const auto& score = result.scores.back();
    expect(score.metric.name == "xpsnr" && score.perfect && score.samples.size() == 2 && score.qcs == 100 && score.samples.front().index == 0 && score.samples.back().index == 1, "wrong deferred score");
  }

  if (!real) {
    FrameMetadata::set_original_dimensions(a, 1280, 720);
    FrameMetadata::set_original_dimensions(b, 2560, 1440);

    const std::vector<PairView> pairs{{a, b, 0, 40000, 0}, {a, b, 40000, 40000, 0}};

    for (const string mode : {"nr-mos-start", "nr-mos-cancel", "nr-mos-finish"}) {
      scenario(mode.c_str());

      Client client(metrics::parse({"cvqa-hdr-nr"}, {"nr-sides=right:cvqa-interval=0.04"}, {}, {path}));
      const int refs = av_buffer_get_ref_count(a->buf[0]);

      expect(client.sequence(pairs, ctx, error), "buffer submission");

      const auto ready = [&] {
        if (mode == "nr-mos-cancel") {
          return client.processed() == 1;
        }

        return client.stage() == (mode == "nr-mos-start" ? Stage::Loading : Stage::Finishing);
      };

      const auto limit = Clock::now() + seconds(3);
      while (!ready() && Clock::now() < limit) {
        SDL_Delay(1);
      }

      expect(ready() && client.cancel(), mode + " could not cancel active buffer");

      const auto cancelled = wait_result(client);
      expect(cancelled.error.code == ErrorCode::Cancelled && cancelled.scores.empty() && cancelled.files.empty(), "cancelled buffer published results");
      expect(av_buffer_get_ref_count(a->buf[0]) == refs, "cancelled buffer retained pictures");

      expect(client.sequence(pairs, ctx, error), "buffer retry");

      const auto retry = wait_result(client);
      expect(retry.error.empty() && retry.id == 2 && retry.models.at("cvqa-hdr-nr").warm, "cancelled buffer lost its warm worker");
      expect(retry.scores.at(0).value == 7.5 && retry.scores.at(0).samples.size() == 2 && retry.scores.at(0).minimum == 7.5, "cancelled scores leaked into retry");
    }

    for (const string mode : {"nr-mos-ok", "nr-mos-unavailable", "nr-mos-height", "nr-mos-range", "nr-mos-method", "nr-mos-missing"}) {
      scenario(mode.c_str());

      Client client(metrics::parse({"cvqa-hdr-nr"}, {"nr-sides=right:cvqa-interval=0.04"}, {}, {path}));
      expect(client.sequence({{a, b, 0, 40000, 0}, {a, b, 40000, 40000, 0}}, ctx, error), "MOS submission");

      const auto result = wait_result(client);

      if (mode != "nr-mos-ok" && mode != "nr-mos-unavailable") {
        expect(!result.error.empty() && result.scores.empty(), "invalid MOS accepted " + mode);
        continue;
      }

      expect(result.error.empty() && result.scores.size() == 1, "failed MOS summary " + mode + " " + result.error.detail);

      const auto& score = result.scores.front();
      expect(score.value == 7.5 && score.qcs == 75, "MOS changed the CVQA scale");

      if (mode == "nr-mos-ok") {
        expect(score.mos_height == 1440 && score.estimated_mos == 3.25 && score.mos_method == "interpolated" && score.mos_version == "fixture" && score.mos_unavailable.empty(), "lost MOS estimate");
      } else {
        expect(score.mos_method.empty() && score.mos_unavailable == "calibration-unavailable", "missing MOS diagnostic");
      }
    }

    for (auto* frame : {a, b}) {
      FrameMetadata::set_original_dimensions(frame, 2, 2);
    }

    for (const string mode : {"sv-ok", "sv-count", "sv-trace", "sv-index", "sv-mean", "sv-nan"}) {
      const bool trace = mode != "sv-ok" && mode != "sv-count";

      scenario(mode.c_str());

      Client client(metrics::parse({"simplevqa"}, {trace ? "preload=on:nr-sides=right" : "preload=on:nr-sides=right:simplevqa-step=native:qcs=off"}, {}, {path}));
      const auto preload = wait_result(client);
      expect(!preload.id && preload.models.at("simplevqa").device == "cpu", "SimpleVQA preload");

      auto slow = ctx;
      slow.rate = {trace ? 25u : 1u, 1, 1};

      std::vector<PairView> pairs;
      const int duration = trace ? 40000 : 1000000;

      for (int i = 0; i < (trace ? 65 : 8); ++i) {
        pairs.push_back({a, a, i * duration, duration, 0});
      }

      expect(client.sequence(pairs, slow, error), "SimpleVQA submission");

      const auto result = wait_result(client);

      if (mode != "sv-ok" && mode != "sv-trace" && mode != "sv-mean") {
        expect(!result.error.empty() && result.scores.empty(), "incorrect window metadata accepted");
      } else if (trace) {
        expect(result.error.empty() && result.scores.size() == 1, "SimpleVQA trace " + result.error.detail);

        const auto& score = result.scores.front();
        expect(score.sampling.window == 32 && score.samples.size() == 2 && score.samples.back().index == 32 && score.worst_index == 32 && score.qcs == 56.25, "wrong window summary");
        expect(score.value == (mode == "sv-mean" ? 3.75 : 3.25), "player replaced the worker's pooled value");
      } else {
        expect(result.error.empty() && result.scores.size() == 1 && result.models.at("simplevqa").warm, "SimpleVQA " + result.error.detail);

        const auto& score = result.scores.front();
        expect(score.metric.name == "simplevqa" && score.side == "right" && score.value == 2.75 && score.samples.size() == 8 && score.sampling.strategy == "native" && score.qcs_unavailable == "disabled", "wrong pooled SimpleVQA score");
      }
    }
  }

  if (!real) {
    scenario("seq");
  }

  {
    Client client(options);
    expect(!client.sequence({}, ctx, error), "empty snapshot accepted");

    const auto saved_size = a->buf[0]->size;
    a->buf[0]->size = SIZE_MAX;
    expect(!client.sequence({p}, ctx, error) && error.code == ErrorCode::SnapshotTooLarge, "missing snapshot limit");

    auto live = ctx;
    live.mode = Mode::Capture;
    expect(!client.sequence({p}, live, error) && error.code == ErrorCode::PictureTooLarge, "missing capture byte limit");

    a->buf[0]->size = saved_size;
    FrameMetadata::set_filter_generation(b, 1);
    expect(!client.sequence({p, q}, ctx, error) && error.code == ErrorCode::ComparisonChanged, "mixed filter generations accepted");

    FrameMetadata::set_filter_generation(b, 0);
    FrameMetadata::set_original_dimensions(b, 4, 2);
    expect(!client.sequence({p, q}, ctx, error), "changed source geometry accepted");

    FrameMetadata::set_original_dimensions(b, 2, 2);
    expect(!client.sequence({q, p}, ctx, error), "backwards snapshot accepted");
    expect(client.sequence({p, q}, ctx, error), "snapshot submit failed " + error.detail);

    const auto result = wait_result(client);
    expect(result.error.empty() && result.span_us == 80000 && result.timeline.size() == 2 && result.timeline.back().pts == 40000, "lost sequence clock " + result.error.detail);

    const auto& score = result.scores.at(0);
    expect(score.perfect && score.minimum_perfect && score.worst_index == 0 && score.samples.size() == 2 && score.samples.back().index == 1 && score.qcs == 100 && !score.excluded, "wrong perfect-frame QCS");
  }

  if (!real) {
    {
      // Hold the handshake open. One pair can leave the queue, but the
      // client must refuse a fourth, without cloning another AVFrame.
      const int before = av_buffer_get_ref_count(a->buf[0]);

      scenario("silent");

      Client slow(options);
      auto live = ctx;
      live.mode = Mode::Capture;

      expect(slow.sequence({p}, live, error), "capture did not start");

      for (int i = 1; i < 3; ++i) {
        const auto limit = Clock::now() + seconds(2);

        while (!slow.has_credit() && Clock::now() < limit) {
          SDL_Delay(1);
        }

        expect(slow.append({a, a, 40000 * i, 40000, 0}, error), "missing capture credit");
      }

      expect(!slow.has_credit() && !slow.append(q, error), "slow worker queue exceeded");
      expect(av_buffer_get_ref_count(a->buf[0]) == before + 6, "unbounded capture references");

      slow.cancel();
      expect(wait_result(slow).error.code == ErrorCode::Cancelled, "slow capture not cancelled");

      const auto limit = Clock::now() + seconds(1);

      while (av_buffer_get_ref_count(a->buf[0]) != before && Clock::now() < limit) {
        SDL_Delay(1);
      }

      expect(av_buffer_get_ref_count(a->buf[0]) == before, "capture retained frames after cancellation");
    }

    for (const auto* mode : {"seq-count", "seq-range", "seq-index", "seq-worst", "seq-qcs", "seq-qcs-count", "seq-qcs-applicable", "seq-schedule", "seq-missing", "seq-extra", "seq-next", "seq-plan", "seq-summary", "seq-phase"}) {
      scenario(mode);

      Client client(options);
      expect(client.sequence({p, q}, ctx, error), "could not submit bad sequence");

      const auto result = wait_result(client);
      expect(!result.error.empty() && result.scores.empty(), string("invalid sequence accepted ") + mode);
    }
  } else {
    ctx.mode = Mode::Capture;

    Client client(metrics::parse({"psnr"}, {"threads=1"}, {"psnr=10:19.5"}, {path}));

    for (int attempt = 0; attempt < 2; ++attempt) {
      expect(!client.sequence({p, q}, ctx, error), "capture accepted two initial frames");
      expect(client.sequence({p}, ctx, error), "capture failed " + error.detail);

      const auto deadline = Clock::now() + seconds(3);

      while (!client.processed() && Clock::now() < deadline) {
        SDL_Delay(1);
      }

      expect(client.processed() == 1 && client.has_credit(), "missing consume credit");

      if (!attempt) {
        client.cancel();
        expect(wait_result(client).error.code == ErrorCode::Cancelled, "lost paused cancellation");
        continue;
      }

      expect(client.append({b, a, 40000, 40000, -40000}, error), "held frame rejected");

      client.finish(true);
      expect(!client.has_credit() && !client.append(q, error), "closed capture accepted appends");

      const auto result = wait_result(client);
      expect(result.error.empty() && result.short_eof && result.span_us == 80000 && result.timeline.at(1).shift == -40000 && result.timeline.at(1).right_pts == 0, "capture timing " + result.error.detail);
      expect(result.scores.at(0).qcs == 100 && result.scores.at(0).bounds == fipc::Bounds{10, 19.5}, "lost custom bounds");
    }

    ctx.mode = Mode::Buffer;

    Client disabled(metrics::parse({"psnr"}, {"qcs=off"}, {}, {path}));
    expect(disabled.sequence({p, q}, ctx, error), "disabled QCS submit");
    expect(wait_result(disabled).scores.at(0).qcs_unavailable == "disabled", "QCS switch ignored");
  }

  av_frame_free(&a);
  av_frame_free(&b);
}

string property(const ModelInfo& model, const string& name) {
  for (const auto& field : model.properties) {
    if (field.name == name) {
      return field.value;
    }
  }

  throw std::runtime_error("Missing property " + name);
}

void check_vmaf(const string& path) {
  // Gray ramp in HLG and its independently rendered PQ16 codes at 1000 nits.
  // Put the supported scoring region inside a larger, padded RGB48 canvas.
  const unsigned pq[] = {0, 7107, 12571, 16792, 20238, 23154, 25683, 27915, 29971, 32222, 34699, 37368, 40192, 43138, 46173, 49271};
  VideoFrameBufferPool pool;

  AVFrame* frames[] = {av_frame_alloc(), av_frame_alloc(), av_frame_alloc(), av_frame_alloc()};

  for (int i = 0; i < 4; ++i) {
    auto* f = frames[i];
    pool.allocate(f, 1924, 1082, AV_PIX_FMT_RGB48LE);
    f->format = AV_PIX_FMT_RGB48LE;
    f->width = 1924;
    f->height = 1082;

    f->color_range = AVCOL_RANGE_JPEG;
    f->color_primaries = AVCOL_PRI_BT2020;
    f->color_trc = i < 2 ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084;

    f->pts = 17000;
    std::memset(f->buf[0]->data, i * 49, f->buf[0]->size);

    for (int y = 0; y < 1080; ++y) {
      auto* line = f->data[0] + (y + 1) * f->linesize[0] + 12;

      for (int x = 0; x < 1920; ++x) {
        const int band = ((x + 2 * y + (i % 2)) / 32) % 16;
        const unsigned value = i < 2 ? band * 4369u : pq[band];

        for (int c = 0; c < 3; ++c) {
          AV_WL16(line + 6 * x + 2 * c, value);
        }
      }
    }
  }

  FrameContext ctx{{2, 1, 1920, 1080}};
  ctx.rate = {30, 1, 1};
  ctx.duration_us = 33333;

  {
    FrameContext crop{};
    crop.left_visible = {13, 25, 217, 219};
    crop.right_visible = {450, 6, 215, 216};

    Error why;

    Client client(metrics::parse({"cambi"}, {"roi=visible"}, {}, {path}));
    expect(client.submit(frames[0], frames[3], crop, why), "independent CAMBI submit");

    const auto result = wait_result(client);
    expect(result.error.empty() && !result.scores.empty(), "invalid CAMBI result " + result.error.detail);

    if (result.scores.front().unavailable != "libvmaf-unavailable") {
      expect(
          result.scores.size() == 2 && result.scores[1].side == "right" && result.scores[1].unavailable == "cambi-needs-216x216" && result.scores.front().side == "left" && result.scores.front().effective == "pq" &&
              result.models.at("cambi").device == "cpu",
          "independent CAMBI crop handling");
    }
  }

  // VMAF remains on the CPU even with a preferred learned accelerator.
  const auto options = metrics::parse({"vmaf"}, {"threads=2:device=cuda"}, {}, {path});
  Error error;

  {
    Client client(options);
    double expected = -1;

    for (int variant = 0; variant < 3; ++variant) {
      auto* left = frames[variant == 1 ? 2 : 0];
      auto* right = frames[variant == 0 ? 1 : 3];

      ctx.mode = Mode::Frame;
      expect(client.submit(left, right, ctx, error), "VMAF frame submit");

      const auto frame = wait_result(client, 30000);
      expect(frame.error.empty() && frame.scores.size() == 1, "invalid frame response " + frame.error.detail);

      if (frame.scores.front().unavailable == "libvmaf-unavailable") {
        break;  // portable build
      }

      const auto& meta = frame.models.at("vmaf");

      expect(
          meta.device == "cpu" && property(meta, "id") == "hdr_vmaf_v1.1.8_3d0h" && property(meta, "depth") == "10" && property(meta, "color-ref") == "limited:bt2020:pq:bt2020nc" &&
              property(meta, "color-dist") == property(meta, "color-ref") && property(meta, "sha256") == "10c9ad02b10ebf77507cf2ba5825c9b60d0a1d95c811e5f382085bb9f26103ad",
          "incorrect VMAF model " + frame.scores.front().unavailable);

      const auto value = frame.scores.front().value;

      if (!variant) {
        expected = value;
      }

      expect(value > 0 && value <= 100 && std::abs(value - expected) < 1e-6, "different HLG and PQ scores");

      const PairView p{left, right, 17000, 33333, 0}, q{left, right, 50333, 33333, 0};

      for (const auto mode : {Mode::Buffer, Mode::Capture}) {
        ctx.mode = mode;

        if (mode == Mode::Buffer) {
          expect(client.sequence({p, q}, ctx, error), "VMAF snapshot");
        } else {
          expect(client.sequence({p}, ctx, error) && client.append(q, error), "VMAF capture");

          client.finish(false);
        }

        const auto result = wait_result(client, 30000);
        expect(result.error.empty() && property(result.models.at("vmaf"), "sha256") == property(meta, "sha256") && result.scores.size() == 1, "VMAF sequence response " + result.error.detail);

        const auto& score = result.scores.front();

        expect(
            score.samples.size() == 2 && score.samples[0].index == 0 && score.samples[1].index == 1 && result.timeline.at(1).pts == 50333 && score.qcs_unavailable.empty() && score.bounds == fipc::Bounds{70, 100} &&
                std::abs(score.value - expected) < 1e-6,
            "wrong VMAF trace, clock or pool");
      }
    }

    if (expected >= 0) {
      Client alternate(metrics::parse({"vmaf"}, {"threads=2:vmaf-distance=5h"}, {}, {path}));

      ctx.mode = Mode::Frame;
      expect(alternate.submit(frames[0], frames[1], ctx, error), "5H VMAF frame submit");

      const auto frame = wait_result(alternate, 30000);
      expect(frame.error.empty() && property(frame.models.at("vmaf"), "id") == "hdr_vmaf_v1.1.8_5d0h", "wrong VMAF viewing distance");
    }
  }

  for (auto*& f : frames) {
    av_frame_free(&f);
  }
}

void check_real(const string& path) {
  check_sequence(path, true);
  check_vmaf(path);
  check_golden48(path);
  check_levels(path);

  {
    Client client(metrics::parse({"psnr,simplevqa,xpsnr"}, {}, {}, {path}));
    submit(client, 64, true);

    const auto reply = success(client);
    expect(reply.scores.size() == 4, "missing mixed single-frame results");

    for (const auto& score : reply.scores) {
      expect(score.metric.name == "psnr" ? score.perfect : score.unavailable == "requires-sequence", "single-frame request lost PSNR or the sequence-only diagnostic");
    }
  }

  Client client(metrics::parse({"psnr,ssim,msssim,vmaf"}, {"threads=2"}, {}, {path}));

  for (unsigned i = 1; i <= 2; ++i) {
    submit(client, 64, true);

    const auto reply = success(client);
    expect(reply.id == i && reply.scores.size() == 4, "real CPU report");

    for (const auto& score : reply.scores) {
      if (score.metric.name == "psnr") {
        expect(score.perfect, "perfect PSNR");
      } else if (score.metric.name == "vmaf") {
        expect(score.unavailable == "unknown-cadence" || score.unavailable == "vmaf-needs-1080p-or-2160p", "invalid VMAF inputs");
      } else {
        expect(score.value > 0.99999, "identical pair similarity");
      }
    }
  }
}

void check_learned(const string& path) {
  for (const string sides : {"both", "left", "right"}) {
    scenario("nr-ok");

    Client client(metrics::parse({"nr"}, {"nr-sides=" + sides + ":preload=on"}, {}, {path}));
    const auto preload = wait_result(client);
    expect(!preload.id && !preload.models.at("cvqa-hdr-nr").warm && preload.models.at("cvqa-hdr-nr").device == "cpu", "model not preloaded");

    for (int i = 0; i < 2; ++i) {
      submit_golden48(client);

      const auto result = success(client);
      const auto& model = result.models.at("cvqa-hdr-nr");

      expect(model.warm && model.allocated == 256 && model.reserved == 512, "model state lost");
      expect(result.scores.size() == (sides == "both" ? 2 : 1), "wrong number of estimates");

      for (const auto& score : result.scores) {
        expect((sides == "both" || score.side == sides) && score.effective == "pq" && score.raw == -0.05 && score.value == (score.side == "left" ? 10.13 : 7.4), "incorrect attribution or clipped estimate");
      }
    }
  }

  for (const string device : {"mps", "gpu"}) {
    scenario(device == "mps" ? "nr-mps" : "nr-cuda");

    Client client(metrics::parse({"cvqa-hdr-nr"}, {"device=" + device + ":preload=on"}, {}, {path}));
    const auto preload = wait_result(client);
    expect(preload.error.empty() && preload.models.at("cvqa-hdr-nr").device == (device == "mps" ? "mps" : "cuda"), "wrong preload device");

    submit_golden48(client);
    expect(success(client).models.at("cvqa-hdr-nr").device == preload.models.at("cvqa-hdr-nr").device, "wrong inference device");
  }

  struct InvalidDevice {
    const char* mode;
    string requested;
  };

  for (const auto& test : {
           InvalidDevice{"nr-mps", "auto"},
           {"nr-mps", "gpu"},
           {"nr-mps-fallback", "mps"},
           {"nr-device", "mps"},
           {"nr-device", "gpu"},
       }) {
    scenario(test.mode);

    Client client(metrics::parse({"cvqa-hdr-nr"}, {"device=" + test.requested}, {}, {path}));
    submit_golden48(client);

    const auto result = wait_result(client);
    expect(result.error.detail.find("device") != string::npos && result.scores.empty(), "invalid device reply for " + test.requested);
  }

  scenario("nr-oom");

  {
    Client client(metrics::parse({"cvqa-hdr-nr"}, {}, {}, {path}));
    submit_golden48(client);

    const auto result = success(client);
    expect(result.scores.size() == 2 && result.scores[0].unavailable == "out-of-memory" && result.scores[1].value == 7.4, "failed side hid valid estimate");
  }

  for (const string mode : {"nr-reserved", "nr-metadata", "nr-mismatch", "nr-missing", "nr-memory", "nr-digest", "nr-duplicate", "nr-duplicate-load", "nr-nan"}) {
    scenario(mode.c_str());

    Client client(metrics::parse({"nr"}, {}, {}, {path}));
    submit_golden48(client);

    const auto result = wait_result(client);
    expect(!result.error.empty() && result.scores.empty() && result.models.empty(), mode + " accepted invalid NR negotiation or estimates");
  }

  scenario("nr-stall");

  {
    Timeouts timeouts;
    timeouts.load = milliseconds(200);

    Client client(metrics::parse({"nr"}, {"preload=on"}, {}, {path}), timeouts);
    expect(wait_result(client).error.code == ErrorCode::Timeout, "stuck model load did not time out");
  }
}

// Run from a private test directory. Exercise the same worker, IPC thread
// and writer as playback, including failures late in the exchange.
void export_case(const string& path, const string& name) {
  const bool trace = name == "windows" || name == "failed-windows";
  const bool simple = name == "simple" || trace;
  const bool frame = name == "frame";
  const bool manual = name == "seal";
  const bool single = name == "json" || name == "csv";

  const string format = name == "off" || manual ? "off" : single ? name : "both";

  const auto worker = name == "cancel" ? "silent" : name == "failed" ? "seq-end-index" : "seq-end";
  scenario(frame ? "nr-oom" : name == "failed-windows" ? "sv-failed" : trace ? "sv-trace" : simple ? "sv-ok" : worker);

  const bool extension = name == "extension" || name == "sparse";
  const auto selection = frame ? "cvqa-hdr-nr" : simple ? "simplevqa" : extension ? "probes" : "psnr,xpsnr";
  string settings = "device=cpu:threads=1:export=" + format;

  if (simple) {
    settings += ":preload=on:nr-sides=right";

    if (!trace) {
      settings += ":simplevqa-step=native:qcs=off";
    }
  }

  if (extension) {
    const auto help = metric_help(path);
    expect(help.find("probes") != string::npos && help.find("probe-mode=quick") != string::npos, "installed worker missing from help");
    settings += ":probe-mode=full";
  }

  auto options = metrics::parse({selection}, {settings}, {}, {path});

  if (name == "disabled") {
    options.qcs = false;
  }

  Client client(options);

  if (frame) {
    submit_golden48(client);
  } else {
    if (simple) {
      expect(!wait_result(client).id, "expected preload");
    }

    FrameContext ctx{{0, 0, 2, 2}};
    ctx.mode = name == "cancel" ? Mode::Capture : Mode::Buffer;
    ctx.rate = {simple && !trace ? 1u : 25u, 1, 1};
    ctx.left_file = "/private/left.mkv";
    ctx.right_file = "https://user:token@example.org/media/right.mkv?key=secret";

    if (name == "names") {
      ctx.left_file = "/private/=Hé,\"llo\"\n%05d.mkv";
      ctx.right_file = "C:\\private\\@測試.mp4";
    }

    VideoFrameBufferPool pool;
    auto* a = av_frame_alloc();

    pool.allocate(a, 2, 2, AV_PIX_FMT_RGB24);
    a->width = a->height = 2;
    a->format = AV_PIX_FMT_RGB24;
    std::memset(a->buf[0]->data, 0, a->buf[0]->size);
    FrameMetadata::set_filter_generation(a, 0);
    a->pts = 0;

    auto* b = av_frame_clone(a);
    b->pts = 40000;

    std::vector<PairView> pairs{{a, a, 0, 40000, 0}, {b, b, 40000, 40000, 0}};

    if (simple) {
      pairs.clear();

      const int duration = trace ? 40000 : 1000000;

      for (int i = 0; i < (trace ? 65 : 8); ++i) {
        pairs.push_back({a, a, i * duration, duration, -25000});
      }
    }

    if (name == "cancel") {
      pairs.resize(1);
    }

    Error error;
    if (!client.sequence(pairs, ctx, error)) {
      throw std::runtime_error(error.detail);
    }

    av_frame_free(&a);
    av_frame_free(&b);
  }

  if (name == "cancel") {
    expect(client.cancel(), "cancellation lost");
  }

  auto result = wait_result(client);

  if (name == "cancel") {
    expect(result.error.code == ErrorCode::Cancelled && result.files.empty(), "cancelled export");
    return;
  }

  expect((name == "failed") == !result.error.empty(), "unexpected terminal status " + result.error.detail);

  if (name == "disk") {
    expect(!result.export_error.empty() && result.files.empty() && result.scores.at(0).perfect, "write failure lost scores");
    return;
  }

  expect(result.export_error.empty(), result.export_error);
  expect(result.files.size() == (format == "off" ? 0u : single ? 1u : 2u), "wrong report count");

  if (name == "extension") {
    // Exercise presentation independently of the RGB24 wire fixture.
    result.left.transfer = result.right.transfer = "hlg";
    const auto report = metrics::console_report(result, options, false);
    expect(report.find("HLG → PQ") == string::npos, "invented a transfer conversion");
    expect(report.find("Late(6.00 JOD)") != string::npos, "missing score unit");
    expect(metrics::console_report(result, options, true).find("converted-comparison-pixels") == string::npos, "assumed YUV input");

    auto& score = result.scores.at(2);
    score.mos_method = "anchor";
    score.estimated_mos = 3.75;
    expect(metrics::result_message(result, options).find("Side est. MOS 3.75") != string::npos, "wrong MOS label");
  }

  if (manual) {
    // Let the harness interrupt or race the publisher after both closes.
    options.export_format = metrics::Export::Both;

    const std::atomic<bool> stop{false};

    metrics::write_export(result, options, stop, [] {
      emit("closed");
      return line() == "publish";
    });
  }
}

void check_discovery() {
  const auto* path = SDL_getenv("PATH");
  const string saved = path ? path : "";
  expect(SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "PATH", ".", true), "cannot replace test PATH");

  {
    Client client(metrics::parse({"psnr"}, {}, {}, {}));
    submit(client);
    expect(wait_result(client).error.code == ErrorCode::NotFound, "implicit current-directory search");
  }

  expect(SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "PATH", saved.c_str(), true), "cannot restore test PATH");
}

void check_preload_inputs(const string& path) {
  scenario("vm-preload");

  const fipc::Rect area{0, 0, 320, 180};
  const PreloadInputs inputs{
      {area, area, "hlg", "bt2020", "bt2020nc", "limited", "full", 10, 16},
      {area, area, "bt709", "bt709", "bt709", "limited", "full", 8, 16},
  };

  for (const string sides : {"left", "right", "both"}) {
    const auto options = metrics::parse({"cvqa-hdr-nr,simplevqa"}, {"preload=on:nr-sides=" + sides}, {}, {path});
    Client client(options, {}, inputs);
    const auto result = wait_result(client);

    expect(result.error.empty() && result.models.count("cvqa-hdr-nr"), "missing CVQA preload");
    expect(result.models.count("simplevqa") == (sides != "left"), "wrong SimpleVQA preload for " + sides);
  }
}

void check_sdr_pictures() {
  AVFrame frame{};
  frame.width = frame.height = 32;
  frame.format = AV_PIX_FMT_RGB48LE;
  frame.color_range = AVCOL_RANGE_JPEG;

  const struct {
    AVColorTransferCharacteristic trc;
    AVColorPrimaries primaries;
    const char* transfer;
    const char* gamut;
  } inputs[] = {
      {AVCOL_TRC_BT2020_10, AVCOL_PRI_BT2020, "bt2020-10", "bt2020"},
      {AVCOL_TRC_BT2020_12, AVCOL_PRI_BT2020, "bt2020-12", "bt2020"},
      {AVCOL_TRC_BT709, AVCOL_PRI_BT2020, "bt709", "bt2020"},
      {AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_SMPTE432, "srgb", "smpte432"},
      {AVCOL_TRC_LINEAR, AVCOL_PRI_SMPTE432, "linear", "smpte432"},
      {AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709, "gamma22", "bt709"},
  };

  for (const auto& input : inputs) {
    frame.color_trc = input.trc;
    frame.color_primaries = input.primaries;

    const auto picture = describe_picture(frame, ConversionFit::Stretch, {1, {203}}, nullptr);
    expect(!picture.hdr() && picture.white == 203 && picture.transfer == input.transfer && picture.primaries == input.gamut, "lost SDR color tags");
  }
}

void check_fake(const string& path) {
  const Timeouts deadlines{milliseconds(750), milliseconds(500), milliseconds(500)};
  const auto options = metrics::parse({"psnr"}, {}, {}, {path});

  check_discovery();
  check_sdr_pictures();
  check_preload_inputs(path);
  check_sequence(path, false);
  check_learned(path);

  {
    scenario("golden");

    Client client(options);
    submit(client, 2, true);
    expect(success(client).scores.at(0).value == 1, "wrong golden score");
  }

  for (const auto* selection : {"missing", "simplevqa"}) {
    scenario("reuse");
    Client client(metrics::parse({selection}, {}, {}, {path}));
    submit(client);

    expect(wait_result(client).error.code == ErrorCode::Selection, "invalid frame selection accepted");
  }

  {
    scenario("reuse");

    auto preload = options;
    preload.preload = true;

    Client client(preload);
    auto hello = wait_result(client);
    expect(hello.id == 0 && hello.error.empty() && !hello.worker.empty(), "preload: " + hello.error.detail);

    for (int i = 1; i <= 2; ++i) {
      submit(client);
      expect(success(client).scores.at(0).value == i, "worker not reused");
    }
  }

  for (const char* mode : {"skip", "error"}) {
    scenario(mode);

    Client client(options);
    submit(client);
    expect(!success(client).scores.at(0).unavailable.empty(), "lost nonfatal reason");
  }

  {
    scenario("exit-after-job");

    Client client(options);
    submit(client);
    success(client);
    SDL_Delay(200);
    submit(client);

    expect(success(client).id == 2, "idle exit should reconnect");
  }

  {
    scenario("silent");

    auto preload = options;
    preload.preload = true;

    Client client(preload, deadlines);
    submit(client);
    client.cancel();

    expect(wait_result(client).id == 0, "missing preload report");
    expect(wait_result(client).error.code == ErrorCode::Cancelled, "lost request cancelled during preload");

    scenario("retry");
    submit(client);
    expect(success(client).id == 2, "preload retry failed");
  }

  {
    Client missing(metrics::parse({"psnr"}, {}, {}, {"tests/no such program"}), deadlines);
    submit(missing);
    expect(wait_result(missing).error.code == ErrorCode::Launch, "missing executable");
  }

  for (const string mode : {
           "silent",     "old",        "future",      "oversized", "limits",

           "bad-preset", "bad-bounds", "bad-choices", "bad-flags", "bad-option", "duplicate",  "empty",

           "wrong-id",   "wrong-plan", "wrong-index", "nan",       "negative",   "error-none", "bad-done",

           "exit",       "stall",      "inference",   "cancel",
       }) {
    scenario(mode == "cancel" ? "stall" : mode.c_str());

    auto limits = deadlines;

    if (mode == "cancel") {
      // A stalled worker must be dropped well before the normal transfer timeout.
      limits.transfer = seconds(15);
      limits.cancel = milliseconds(100);
    }

    Client client(options, limits);
    submit(client, mode == "stall" || mode == "exit" || mode == "cancel" ? 512 : 32);

    if (mode == "cancel") {
      // The worker stalls after ACCEPT. Cancelling during startup can leave it alive for the retry.
      const auto deadline = Clock::now() + seconds(3);

      while (client.stage() != Stage::Scoring && Clock::now() < deadline) {
        SDL_Delay(1);
      }

      expect(client.stage() == Stage::Scoring, "stalled worker did not reach scoring");
      expect(client.cancel() && !client.cancel(), "duplicate cancellation");
    }

    const auto failed = wait_result(client);
    expect(!failed.error.empty() && failed.scores.empty(), mode + " did not fail cleanly");

    if (mode == "old" || mode == "future") {
      expect(failed.error.code == ErrorCode::IncompatibleWorker, "missing version guidance for " + mode);
      expect(failed.error.detail.find("FIPC/3") != string::npos, "lost protocol diagnostic");
    }

    if (mode == "exit") {
      expect(failed.error.code == ErrorCode::WorkerStopped, "worker exit misclassified");
    }
    if (mode == "cancel") {
      expect(failed.error.code == ErrorCode::Cancelled, "lost cancellation");
    }
    if (mode == "silent" || mode == "stall" || mode == "inference") {
      expect(failed.error.code == ErrorCode::Timeout, mode + ": " + failed.error.detail);
    }

    scenario("retry");
    submit(client);
    expect(success(client).id == 2, mode + " retry failed");
  }

  for (const string mode : {"ignore-quit", "stall"}) {
    scenario(mode.c_str());

    const auto start = Clock::now();

    {
      Client client(options);
      submit(client, 512);

      if (mode == "stall") {
        SDL_Delay(100);
      } else {
        success(client);
      }
    }

    expect(Clock::now() - start < seconds(3), "unbounded shutdown");
  }
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 2 && string(argv[1]) == "--frame-ipc-worker") {
      return worker();
    }

    expect(SDL_Init(0), SDL_GetError());

    if (argc == 3 && string(argv[1]) == "--export-case") {
      export_case(argv[0], argv[2]);
    } else if (argc == 2 && string(argv[1]) == "--discover") {
      for (bool verbose : {false, true}) {
        scenario(verbose ? "verbose" : "quiet");

        auto options = metrics::parse({"psnr"}, {}, {}, {});
        options.worker_diagnostics = verbose;

        Client client(options);
        submit(client);
        expect(success(client).scores.at(0).value == 1, "failed to discover worker");
      }
    } else if (argc == 2) {
      check_real(argv[1]);
    } else {
      check_fake(argv[0]);
    }

    SDL_Quit();

    std::cout << "PASS PixVQA " << (argc == 2 ? "CPU worker" : "client and fake worker") << std::endl;
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL PixVQA: " << e.what() << std::endl;
    return 1;
  }
}
