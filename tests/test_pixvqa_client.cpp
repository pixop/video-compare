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
#include "frame_metadata.h"
#include "metrics_export.h"
#include "metrics_history.h"
#include "metrics_output.h"
#include "pixvqa/fipc.hpp"
#include "pixvqa_client.h"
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

// Exercise a worker with optional models independently of the Python stack.
int learned_worker(const string& mode) {
  const bool mps = mode == "nr-mps" || mode == "nr-mps-fallback";
  const string device = mps ? "mps" : mode == "nr-cuda" ? "cuda" : "cpu";
  const string fallback = mode == "nr-mps-fallback" ? "no-accelerator" : "none";
  const string memory = mps ? " rss=1024 allocated=0 reserved=0" : " rss=1024 allocated=256 reserved=512";

  const auto loaded = [&](const string& id, const string& warm) {
    emit("FIPC/3 LOADED" + id + " metric=cvqa-hdr-nr device=" + device + " warm=" + warm + " fallback=" + fallback + " revision=" + string(40, '1') + " checkpoint=" + string(64, 'a') + " profile=" + string(64, 'b') + memory);
  };

  bool cancelled = false;

  for (;;) {
    const auto begin = fipc::parse(line());
    if (begin.op == "QUIT") {
      return 0;
    }

    const auto id = " id=" + begin.get("id");

    if (begin.op == "PRELOAD") {
      expect(begin.get("metric") == "cvqa-hdr-nr" && begin.get("id") == "0", "wrong preload");

      if (mode == "nr-stall") {
        return hang();
      }

      loaded(id, "no");
      continue;
    }

    expect(begin.op == "BEGIN" && begin.get("metrics") == "cvqa-hdr-nr", "wrong NR request");

    const auto& sides = begin.get("nr-sides");

    const bool before_frames = !cancelled && mode == "nr-mos-start";
    const bool mid_buffer = !cancelled && mode == "nr-mos-cancel";
    const bool after_end = !cancelled && mode == "nr-mos-finish";

    if (before_frames) {
      SDL_Delay(200);
    }

    loaded(id, before_frames || mid_buffer || after_end ? "no" : "yes");

    if (mode == "nr-duplicate-load") {
      loaded(id, "yes");
      return 0;
    }

    if (mode == "nr-device") {
      return 0;
    }

    if (mode.compare(0, 7, "nr-mos-") == 0) {
      const bool legacy = mode == "nr-mos-old";
      expect(legacy ? !begin.fields.count("mos-left-height") && !begin.fields.count("mos-right-height") : begin.get("mos-left-height") == "720" && begin.get("mos-right-height") == "1440", "MOS negotiation");

      emit(
          "FIPC/3 ACCEPT" + id +
          " metrics=cvqa-hdr-nr device=none nr-sides=right"
          " left-region=0:0:0:0 right-region=0:0:2:2 cvqa-step=1");

      auto request = fipc::parse(line());
      int consumed = 0;

      while (request.op == "FRAME") {
        expect(request.integer("index") == unsigned(consumed) && request.integer("left-bytes") == 0 && request.integer("right-bytes") == 12, "wrong MOS payload");

        char pixels[12];
        expect(bool(std::cin.read(pixels, sizeof(pixels))), "truncated MOS pixels");

        // Hold the second reply in flight while the client cancels the buffer.
        if (mid_buffer && consumed) {
          SDL_Delay(200);
        }

        const auto index = " index=" + std::to_string(consumed++);
        const auto score = mid_buffer ? " raw=0.1 value=1" : " raw=0.25 value=7.5";

        emit("FIPC/3 SCORE" + id + index + " metric=cvqa-hdr-nr side=right kind=sample source=bt709 effective=bt709" + score + memory);
        emit("FIPC/3 ACK" + id + index);

        request = fipc::parse(line());
      }

      expect(request.get("id") == begin.get("id"), "wrong MOS job");

      if (before_frames || mid_buffer) {
        expect(request.op == "CANCEL" && (before_frames ? consumed == 0 : consumed > 0 && consumed <= 2), "expected cancellation at a frame boundary");
        emit("FIPC/3 DONE" + id + " count=" + std::to_string(consumed) + " span-us=" + std::to_string(consumed * 40000) + " status=cancelled");

        cancelled = true;
        continue;
      }

      expect(request.op == "END" && request.integer("count") == 2 && consumed == 2, "incorrect MOS end");

      if (after_end) {
        SDL_Delay(200);
      }

      string mos;

      if (mode == "nr-mos-unavailable") {
        mos = " estimated-mos=none mos-version=none mos-height=1440 mos-method=none mos-reason=calibration-unavailable";
      } else if (!legacy && mode != "nr-mos-missing") {
        mos = string(" estimated-mos=") + (mode == "nr-mos-range" ? "5.01" : "3.25") + " mos-height=" + (mode == "nr-mos-height" ? "1080" : "1440") + " mos-method=" + (mode == "nr-mos-method" ? "anchor" : "interpolated") +
              " mos-version=fixture mos-reason=none";
      }

      emit(
          "FIPC/3 SUMMARY" + id +
          " metric=cvqa-hdr-nr side=right samples=2 excluded=0 raw=0.25 value=7.5"
          " reason=none minimum=7.5 worst-index=0 qcs=75 qcs-reason=none lower=0 upper=10" +
          mos);

      emit("FIPC/3 DONE" + id + " count=2 span-us=80000 status=ok");

      if (after_end) {
        cancelled = true;
        continue;
      }

      return 0;
    }

    const auto left = sides == "right" ? "0:0:0:0" : begin.get("left-nr");
    const auto right = sides == "left" ? "0:0:0:0" : begin.get("right-nr");

    emit("FIPC/3 ACCEPT" + id + " metrics=cvqa-hdr-nr device=none nr-sides=" + sides + " left-region=" + (mode == "nr-region" ? "0:0:7:5" : left) + " right-region=" + right);

    if (mode == "nr-region") {
      return 0;
    }

    const auto frame = fipc::parse(line());

    for (const auto& side : {string("left"), string("right")}) {
      const auto n = frame.integer(side + "-bytes");
      const bool selected = sides == "both" || sides == side;
      expect(n == (selected ? (side == "left" ? 5 * 5 : 7 * 3) * 6 : 0), "wrong one-sided packing");

      if (!selected) {
        continue;
      }

      string bytes(n, '\0');
      expect(bool(std::cin.read(&bytes[0], static_cast<std::streamsize>(n))), "truncated NR pixels");

      // The first black pixel is at canvas (2,1) in both input pictures.
      const size_t offset = side == "left" ? 6 * 6 : 2 * 6;
      expect(bytes[offset] == 0 && bytes[offset + 6] == (side == "left" ? 1 : 26), "wrong origin or pitch for NR");
    }

    for (const auto& side : {string("left"), string("right")}) {
      if (sides != "both" && sides != side) {
        continue;
      }

      const auto predicted = mode == "nr-duplicate" ? "left" : side;
      const auto source = begin.get(side + "-trc");
      const auto effective = mode == "nr-transfer" ? "hlg" : "pq";
      const auto raw = mode == "nr-nan" ? "nan" : "-0.05";
      const auto value = side == "left" ? "10.13" : "7.4";

      if (mode == "nr-oom" && side == "left") {
        emit("FIPC/3 ERROR" + id + " index=0 metric=cvqa-hdr-nr side=left reason=out-of-memory");
      } else {
        emit("FIPC/3 SCORE" + id + " index=0 metric=cvqa-hdr-nr side=" + predicted + " kind=single-frame source=" + source + " effective=" + effective + " raw=" + raw + " value=" + value + memory);
      }
    }

    if (mode == "nr-transfer" || mode == "nr-duplicate" || mode == "nr-nan") {
      return 0;
    }

    emit("FIPC/3 ACK" + id + " index=0");
    expect(line() == "FIPC/3 END" + id + " count=1", "expected END");

    emit("FIPC/3 DONE" + id + " count=1 span-us=40000 status=" + (mode == "nr-oom" ? "partial" : "ok"));
  }
}

// The same test executable is a small out-of-process worker. Use real pipes
// to exercise SDL's partial I/O, process exit, back pressure and reaping.
// Test both the original pooled-only greeting and the window extension.
int simple_worker(const string& mode) {
  const string memory = " rss=1024 allocated=256 reserved=512";

  const auto loaded = [&](const string& id, const string& warm) {
    emit("FIPC/3 LOADED id=" + id + " metric=simplevqa device=cpu warm=" + warm + " fallback=none revision=" + string(40, '1') + " checkpoint=" + string(64, 'a') + " backbone=" + string(64, 'b') + memory);
  };

  const auto preload = fipc::parse(line());
  expect(preload.op == "PRELOAD" && preload.get("metric") == "simplevqa", "missing SimpleVQA preload");

  loaded("0", "no");

  const auto begin = fipc::parse(line());
  const bool trace = mode != "sv-ok" && mode != "sv-count";

  const int count = trace ? 65 : 8;
  expect(begin.get("metrics") == "simplevqa" && begin.get("deferred") == "on" && begin.get("qcs") == (trace ? "on" : "off") && begin.get("nr-sides") == "right", "incorrect SimpleVQA selection");
  expect(trace ? begin.get("simple-step") == "32" : !begin.fields.count("simple-step"), "wrong SimpleVQA cadence");

  loaded("1", "yes");

  const string accepted =
      "FIPC/3 ACCEPT id=1 metrics=simplevqa device=none nr-sides=none left-region=0:0:0:0"
      " right-region=0:0:2:2 cvqa-step=0 simple-sides=right";

  emit(accepted + (trace ? mode == "sv-step" ? " simple-step=30" : " simple-step=32" : ""));

  if (mode == "sv-step") {
    return 0;
  }

  for (int i = 0; i < count; ++i) {
    const auto frame = fipc::parse(line());
    expect(frame.integer("left-bytes") == 0 && frame.integer("right-bytes") == 12, "incorrect motion payload");

    for (int j = 0; j < 12; ++j) {
      expect(std::cin.get() == 0, "unexpected motion pixels");
    }

    emit("FIPC/3 ACK id=1 index=" + std::to_string(i));
  }

  expect(line() == "FIPC/3 END id=1 count=" + std::to_string(count), "incorrect SimpleVQA end");

  if (mode == "sv-failed") {
    for (const int index : {0, 32}) {
      emit("FIPC/3 ERROR id=1 index=" + std::to_string(index) + " metric=simplevqa side=right reason=out-of-memory");
    }

    emit(
        "FIPC/3 SUMMARY id=1 metric=simplevqa side=right samples=0 excluded=2 raw=none value=none reason=out-of-memory minimum=none worst-index=none"
        " qcs=none qcs-reason=out-of-memory lower=1 upper=5 rss=0 allocated=0 reserved=0");
    emit("FIPC/3 DONE id=1 count=65 span-us=2600000 status=partial");
    return 0;
  }

  if (trace) {
    emit("FIPC/3 SCORE id=1 index=0 metric=simplevqa side=right value=4.25");
    emit("FIPC/3 SCORE id=1 index=" + string(mode == "sv-index" ? "31" : "32") + " metric=simplevqa side=right value=2.25");

    emit(
        "FIPC/3 SUMMARY id=1 metric=simplevqa side=right samples=2 excluded=0 value=" +
        string(
            mode == "sv-mean"  ? "3.75"
            : mode == "sv-nan" ? "nan"
                               : "3.25") +
        " raw=none reason=none minimum=2.25 worst-index=32"
        " qcs=56.25 qcs-reason=none lower=1 upper=5" +
        memory);

    emit("FIPC/3 DONE id=1 count=65 span-us=2600000 status=ok");

    return mode != "sv-trace" || line() == "FIPC/3 QUIT" ? 0 : 1;
  }

  emit("FIPC/3 POOLED id=1 metric=simplevqa side=right samples=" + string(mode == "sv-count" ? "9" : "8") + " value=2.75 reason=none" + memory);
  emit("FIPC/3 DONE id=1 count=8 span-us=8000000 status=ok");

  return mode == "sv-count" || line() == "FIPC/3 QUIT" ? 0 : 1;
}

// Only the selected, visible HLG crop may leave the player.
int invalid_cambi(const string& mode) {
  const auto begin = fipc::parse(line());
  expect(begin.get("metrics") == "cambi" && begin.get("nr-sides") == "left", "wrong CAMBI request");

  emit("FIPC/3 CAMBI id=1 libvmaf=74f930d commit=74f930d zimg=3.0.6 depth=10");
  const string sides = mode == "vm-cambi-side" ? "both" : "left";

  emit("FIPC/3 ACCEPT id=1 metrics=cambi device=cpu nr-sides=none left-region=13:25:217:219 right-region=0:0:0:0 cambi-sides=" + sides);

  if (mode == "vm-cambi-side") {
    return std::cin.get() == EOF ? 0 : 1;
  }

  const auto frame = fipc::parse(line());
  expect(frame.integer("left-bytes") == 217 * 219 * 6 && !frame.integer("right-bytes"), "unexpected CAMBI pixels");

  string data(217 * 219 * 6, '\0');
  expect(bool(std::cin.read(&data[0], static_cast<std::streamsize>(data.size()))), "truncated CAMBI pixels");

  emit("FIPC/3 SCORE id=1 index=0 metric=cambi side=left source=hlg effective=hlg value=2.5");

  return std::cin.get() == EOF ? 0 : 1;
}

// Check metadata before transferring any picture. Model identifiers are opaque.
int paired_model(const string& mode) {
  const auto begin = fipc::parse(line());

  if (mode == "vm-display" || mode == "vm-no-display") {
    expect(begin.get("metrics") == "cvvdp" && begin.get("cvvdp-display") == "auto", "missing display negotiation");

    if (mode == "vm-display") {
      // The submitted pair contains two default HLG pictures.
      emit("FIPC/3 CVVDP id=1 display=standard_hdr_pq device=cpu warm=no fallback=none revision=" + string(40, 'b') + " rss=1024 allocated=0 reserved=0");
    }

    emit("FIPC/3 ACCEPT id=1 metrics=cvvdp device=cpu");

    return std::cin.get() == EOF ? 0 : 1;
  }

  expect(begin.get("metrics") == "vmaf" && begin.get("deferred") == "on", "missing VMAF negotiation");

  const string color = mode == "vm-sdr" ? "unset" : "limited:bt2020:pq:bt2020nc";

  if (mode != "vm-missing") {
    const string digest(64, mode == "vm-hash" ? 'z' : '1');
    const string rate = mode == "vm-rate" ? "24" : "30";

    emit("FIPC/3 VMAF id=1 model=new-revision sha256=" + digest + " libvmaf=74f930d commit=74f930d zimg=3.0.6 fps-num=" + rate + " fps-den=1 depth=10 chroma=420 color-ref=" + color + " color-dist=" + (mode == "vm-color" ? "unset" : color));
  }

  emit("FIPC/3 ACCEPT id=1 metrics=vmaf device=cpu");

  if (mode == "vm-revision") {
    const auto frame = fipc::parse(line());
    const auto bytes = frame.integer("left-bytes") + frame.integer("right-bytes");
    string pixels(bytes, '\0');
    expect(bool(std::cin.read(&pixels[0], static_cast<std::streamsize>(bytes))), "truncated VMAF input");

    emit("FIPC/3 ACK id=1 index=0");
    expect(line() == "FIPC/3 END id=1 count=1", "expected VMAF end");

    emit("FIPC/3 SCORE id=1 index=0 metric=vmaf value=105");
    emit("FIPC/3 DONE id=1 count=1 span-us=33333 status=ok");
    return 0;
  }

  return std::cin.get() == EOF ? 0 : 1;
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

  if (mode == "old") {
    emit("FIPC/2 READY");
    return 0;
  }

  if (mode == "oversized") {
    emit(string(5000, 'x'));
    return 0;
  }

  const bool golden48 = mode == "golden48" || mode == "bad-clamp" || mode == "bad-domain";
  const bool learned = mode.compare(0, 3, "nr-") == 0;
  const bool sequence = mode.compare(0, 3, "seq") == 0;

  const bool golden = sequence || mode == "golden" || golden48 || mode == "golden-nr";
  const bool deferred = mode.compare(0, 7, "seq-end") == 0;
  const bool sv = mode.compare(0, 3, "sv-") == 0;
  const bool vm = mode.compare(0, 3, "vm-") == 0;
  const bool mos = mode.compare(0, 7, "nr-mos-") == 0;
  const bool extension = mode == "future" || mode == "capability";

  std::ifstream fixture(
      deferred || sv || vm || mos || extension ? "tests/fixtures/fipc34.golden"
      : sequence                               ? "tests/fixtures/fipc33.golden"
      : learned || mode == "golden-nr"         ? "tests/fixtures/fipc32.golden"
      : golden48 || mode == "preview"          ? "tests/fixtures/fipc31.golden"
                                               : "tests/fixtures/fipc3.golden");

  expect(bool(fixture), "cannot open shared FIPC/3 fixture");

  string record;

  while (std::getline(fixture, record)) {
    if (!record.empty() && record.back() == '\r') {
      record.pop_back();
    }

    auto body = record.substr(2);

    if (mode == "future") {
      body.replace(body.find("minor=4"), 7, "minor=5");
    }
    if (mode == "capability") {
      body.insert(body.find("modes=") + 6, "optional,");
    }
    if (mode == "nr-mos-old") {
      body.erase(body.find(",cvqa-mos"), string(",cvqa-mos").size());
    }

    if (mode == "sv-ok" || mode == "sv-count") {
      // A 3.4 worker without the optional trace capability.
      body.erase(body.find(",simplevqa", body.find(" qcs=")), string(",simplevqa").size());
    }

    if (mode == "vm-chip-old") {
      body.erase(body.find(",chipqa-preload"), string(",chipqa-preload").size());
    }

    if (mode == "vm-old") {
      for (const string token : {",vmaf-distance", ",cambi", ",cvvdp,hdr-chipqa", ",cvvdp"}) {
        body.erase(body.find(token), token.size());
      }
    }

    if (sequence && record[0] == '<') {
      const auto replace = [&](const string& from, const string& to) {
        if (body.find(from) != string::npos) {
          body.replace(body.find(from), from.size(), to);
        }
      };

      if (mode == "seq-end-index") {
        replace("index=1 metric=xpsnr", "index=0 metric=xpsnr");
      }
      if (mode == "seq-end-metric") {
        replace("index=1 metric=xpsnr", "index=1 metric=psnr");
      }

      if (mode == "seq-end-partial") {
        replace("SCORE id=1 index=1 metric=xpsnr value=inf", "ERROR id=1 index=1 metric=xpsnr reason=irregular-cadence");
        replace(
            "metric=xpsnr side=pair samples=2 excluded=0 value=inf raw=none reason=none minimum=inf worst-index=0 qcs=100 qcs-reason=none",
            "metric=xpsnr side=pair samples=1 excluded=1 value=none raw=none reason=irregular-cadence minimum=inf worst-index=0 qcs=none qcs-reason=irregular-cadence");
        replace("status=ok", "status=partial");
      }

      if (mode == "seq-count") {
        replace("samples=2", "samples=1");
      }
      if (mode == "seq-range") {
        replace("lower=30", "lower=31");
      }
      if (mode == "seq-index") {
        replace("ACK id=1 index=1", "ACK id=1 index=0");
      }

      if (mode == "seq-worst") {
        replace("worst-index=0", "worst-index=1");
      }
      if (mode == "seq-qcs") {
        replace("qcs=100", "qcs=101");
      }

      if (mode == "seq-qcs-count" || mode == "seq-qcs-applicable") {
        replace("qcs=100 qcs-reason=none", mode == "seq-qcs-count" ? "qcs=none qcs-reason=need-two-samples" : "qcs=none qcs-reason=not-applicable");
      }

      if (mode == "seq-schedule") {
        replace("cvqa-step=0", "cvqa-step=1");
      }
      if (mode == "seq-missing") {
        replace(" cvqa-step=0", "");
      }
      if (mode == "seq-extra") {
        replace("cvqa-step=0", "cvqa-step=0 simple-step=0");
      }
    }

    if (learned && body.find("models=none") != string::npos) {
      body.replace(body.find("models=none"), 11, "models=cvqa-hdr-nr");
    }

    if (record[0] == '<') {
      if (mode == "bad-clamp" && body.find(" SCORE ") != string::npos) {
        emit("FIPC/3 SCORE id=1 index=0 metric=pu21-psnr value=inf clamp=invalid");
        return 0;
      }

      if (mode == "bad-domain" && body.find(" SKIP ") != string::npos) {
        emit("FIPC/3 ACCEPT id=1 metrics=psnr,pu21-psnr,pu21-ssim device=cpu");

        // The client must reject the plan before sending the FRAME record.
        return std::cin.get() == EOF ? 0 : 1;
      }

      if (mode == "limits") {
        auto copy = body;
        copy.replace(copy.find("26542080"), 8, "3");
        emit(copy);
      } else {
        emit(body);
      }
    } else if (record[0] == '>') {
      const auto received = line();
      expect(received == body, "wrong control record for golden exchange " + received);
    } else {
      expect(record[0] == '#', "unknown fixture entry");

      for (size_t i = 0; i < body.size(); i += 2) {
        expect(std::cin.get() == std::stoi(body.substr(i, 2), nullptr, 16), "incorrect pixel or row padding");
      }
    }

    if (!golden) {
      break;
    }
  }

  if (golden) {
    return 0;
  }

  if (learned) {
    return learned_worker(mode);
  }

  if (sv) {
    return simple_worker(mode);
  }

  if (mode == "vm-preload") {
    for (;;) {
      const auto request = fipc::parse(line());

      if (request.op == "QUIT") {
        return 0;
      }

      expect(request.op == "PRELOAD", "unexpected command during preload");
      emit("FIPC/3 SKIP id=0 metric=" + request.get("metric") + " reason=missing-runtime");
    }
  }

  if (mode == "vm-chip" || mode == "vm-chip-old") {
    if (mode == "vm-chip") {
      const auto preload = fipc::parse(line());
      expect(preload.op == "PRELOAD" && preload.get("metric") == "hdr-chipqa" && preload.get("nr-sides") == "right" && preload.get("device") == "cpu" && preload.get("threads") == "3", "wrong HDR-ChipQA preload");

      emit("FIPC/3 LOADED id=0 metric=hdr-chipqa device=cpu warm=no fallback=none revision=" + string(40, '1') + " checkpoint=" + string(64, '2') + " scaler=" + string(64, '3') + " rss=123 allocated=0 reserved=0");
    }

    expect(fipc::parse(line()).op == "QUIT", "unexpected HDR-ChipQA command");
    return 0;
  }

  if (mode == "vm-old") {
    return 0;
  }
  if (mode == "vm-cambi-side" || mode == "vm-cambi-trc") {
    return invalid_cambi(mode);
  }

  if (vm) {
    return paired_model(mode);
  }

  int serial = 0;

  for (;;) {
    const auto begin = fipc::parse(line());
    if (begin.op == "QUIT") {
      return mode == "ignore-quit" ? hang() : 0;
    }

    expect(begin.op == "BEGIN", "expected BEGIN");

    const auto id = " id=" + begin.get("id");

    if (mode == "preview") {
      expect(begin.get("format") == "rgb48le" && begin.get("roi") == "0:0:320:180", "preview changed format or geometry");

      emit("FIPC/3 ACCEPT" + id + " metrics=pu21-psnr device=cpu");

      const auto frame = fipc::parse(line());

      for (const auto& side : {string("left"), string("right")}) {
        const auto n = frame.integer(side + "-bytes");
        expect(n == 320 * 180 * 6, "unexpected preview payload length");

        string bytes(n, '\0');
        expect(bool(std::cin.read(&bytes[0], static_cast<std::streamsize>(n))), "truncated preview frame");

        const auto expected = begin.get(side + "-trc") == "pq" ? 38060 : 49151;

        for (size_t i = 0; i < n; i += 2) {
          expect(AV_RL16(bytes.data() + i) == expected, "display leaked into RGB48");
        }
      }

      const auto value = begin.get("left") == "right-2" ? "2" : "1";
      emit("FIPC/3 SCORE" + id + " index=0 metric=pu21-psnr value=" + value + " clamp=none");
      emit("FIPC/3 ACK" + id + " index=0");

      expect(line() == "FIPC/3 END" + id + " count=1", "expected END");

      emit("FIPC/3 DONE" + id + " count=1 span-us=unknown status=ok");
      continue;
    }

    if (mode == "wrong-id") {
      emit("FIPC/3 ACCEPT id=42 metrics=psnr device=cpu");
      return 0;
    }

    if (mode == "wrong-plan") {
      emit("FIPC/3 ACCEPT" + id + " metrics=vmaf device=cpu");
      return 0;
    }

    if (mode == "skip") {
      emit("FIPC/3 SKIP" + id + " metric=psnr reason=unsupported-device");
      emit("FIPC/3 DONE" + id + " count=0 span-us=0 status=unavailable");
      continue;
    }

    emit("FIPC/3 ACCEPT" + id + " metrics=psnr device=cpu");

    if (mode == "stall") {
      return hang();
    }
    if (mode == "exit") {
      return 0;
    }

    const auto frame = fipc::parse(line());
    const auto n = frame.integer("left-bytes") + frame.integer("right-bytes");

    string pixels(n, '\0');
    expect(bool(std::cin.read(&pixels[0], static_cast<std::streamsize>(n))), "truncated frame");

    if (mode == "inference") {
      return hang();
    }

    if (mode == "playback") {
      SDL_Delay(250);
    }

    const string index = mode == "wrong-index" ? "1" : "0";

    const bool failed = mode == "error" || mode == "error-none";

    if (failed) {
      emit("FIPC/3 ERROR" + id + " index=0 metric=psnr reason=" + (mode == "error" ? "evaluation-failed" : "none"));
    } else {
      const auto score = mode == "nan" ? "nan" : mode == "negative" ? "-1" : std::to_string(++serial);
      emit("FIPC/3 SCORE" + id + " index=" + index + " metric=psnr value=" + score);
    }

    emit("FIPC/3 ACK" + id + " index=0");

    if (mode == "wrong-index" || mode == "nan") {
      return 0;
    }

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
    ref->color_trc = AVCOL_TRC_SMPTE2084;
    expect(!client.submit(ref, test, context, error) && error.code == ErrorCode::ReferenceColor, "accepted PQ");

    ref->color_trc = AVCOL_TRC_ARIB_STD_B67;
    expect(!client.submit(ref, test, context, error), "accepted HLG");

    ref->color_trc = AVCOL_TRC_BT709;
    test->color_trc = AVCOL_TRC_SMPTE2084;
    expect(!client.submit(ref, test, context, error) && error.code == ErrorCode::TestColor, "wrong test color error");

    test->color_trc = AVCOL_TRC_UNSPECIFIED;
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

void submit_golden48(Client& client, bool nr = false) {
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

  if (!nr) {
    test->color_primaries = AVCOL_PRI_BT709;
    expect(!client.submit(ref, test, context, error), "accepted incorrect PQ primaries");

    test->color_primaries = AVCOL_PRI_BT2020;
    test->color_range = AVCOL_RANGE_MPEG;
    expect(!client.submit(ref, test, context, error), "accepted unexpanded limited RGB");

    test->color_range = AVCOL_RANGE_JPEG;
  }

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
  expect(reply.scores.size() == 3 && reply.scores[0].unavailable == "different-sample-domains" && reply.scores[1].unavailable == "requires-11x11" && reply.scores[2].perfect && reply.scores[2].clamp == "both", "mixed-domain golden scores");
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
          result.scores.size() == 4 && result.scores[0].name == "vmaf" && result.scores[1].name == "pu21-psnr" && std::abs(result.scores[1].value - test.second) < 0.00001 && result.scores[1].clamp == "none",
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
  expect(sdr.error.empty() && sdr.scores.size() == 4 && sdr.scores[1].name == "psnr" && sdr.scores[1].value > 0 && sdr.left.white == 203 && sdr.right.white == 100, "SDR RGB48 was treated as HDR");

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
  const auto options = metrics::parse({"psnr"}, {"device=cpu:threads=1"}, {}, {path});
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
    expect(score.name == "xpsnr" && score.perfect && score.samples.size() == 2 && score.qcs == 100 && score.samples.front().index == 0 && score.samples.back().index == 1, "wrong deferred score");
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

    for (const string mode : {"nr-mos-ok", "nr-mos-old", "nr-mos-unavailable", "nr-mos-height", "nr-mos-range", "nr-mos-method", "nr-mos-missing"}) {
      scenario(mode.c_str());

      Client client(metrics::parse({"cvqa-hdr-nr"}, {"nr-sides=right:cvqa-interval=0.04"}, {}, {path}));
      expect(client.sequence({{a, b, 0, 40000, 0}, {a, b, 40000, 40000, 0}}, ctx, error), "MOS submission");

      const auto result = wait_result(client);

      if (mode != "nr-mos-ok" && mode != "nr-mos-old" && mode != "nr-mos-unavailable") {
        expect(!result.error.empty() && result.scores.empty(), "invalid MOS accepted " + mode);
        continue;
      }

      expect(result.error.empty() && result.scores.size() == 1, "failed MOS summary " + mode + " " + result.error.detail);

      const auto& score = result.scores.front();
      expect(score.value == 7.5 && score.qcs == 75, "MOS changed the CVQA scale");

      if (mode == "nr-mos-ok") {
        expect(score.mos_height == 1440 && score.estimated_mos == 3.25 && score.mos_method == "interpolated" && score.mos_version == "fixture" && score.mos_unavailable.empty(), "lost MOS estimate");
      } else {
        expect(score.mos_method.empty() && score.mos_unavailable == (mode == "nr-mos-old" ? "worker-unsupported" : "calibration-unavailable"), "missing MOS diagnostic");
      }
    }

    for (auto* frame : {a, b}) {
      FrameMetadata::set_original_dimensions(frame, 2, 2);
    }

    for (const string mode : {"sv-ok", "sv-count", "sv-trace", "sv-index", "sv-mean", "sv-nan", "sv-step"}) {
      const bool trace = mode != "sv-ok" && mode != "sv-count";

      scenario(mode.c_str());

      Client client(metrics::parse({"simplevqa"}, {"preload=on:nr-sides=right"}, {}, {path}));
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
        expect(score.windows && score.samples.size() == 2 && score.samples.back().index == 32 && score.worst_index == 32 && score.qcs == 56.25, "wrong window summary");
        expect(score.value == (mode == "sv-mean" ? 3.75 : 3.25), "player replaced the worker's pooled value");
      } else {
        expect(result.error.empty() && result.scores.size() == 1 && result.models.at("simplevqa").warm, "SimpleVQA " + result.error.detail);

        const auto& score = result.scores.front();
        expect(score.name == "simplevqa" && score.side == "right" && score.value == 2.75 && score.samples.empty() && score.spatial_samples == 8, "wrong pooled SimpleVQA score");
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

    for (const auto* mode : {"seq-count", "seq-range", "seq-index", "seq-worst", "seq-qcs", "seq-qcs-count", "seq-qcs-applicable", "seq-schedule", "seq-missing", "seq-extra", "preview"}) {
      scenario(mode);

      Client client(options);
      expect(client.sequence({p, q}, ctx, error), "could not submit bad sequence");

      const auto result = wait_result(client);
      expect(!result.error.empty() && result.scores.empty(), string("invalid sequence accepted ") + mode);

      if (string(mode) == "preview") {
        expect(result.error.code == ErrorCode::IncompatibleWorker && result.error.detail.find("FIPC/3.3") != string::npos, "missing version guidance");
      }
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

void check_vmaf(const string& path, bool real) {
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

    if (real) {
      Client client(metrics::parse({"cambi"}, {"roi=visible"}, {}, {path}));
      expect(client.submit(frames[0], frames[3], crop, why), "independent CAMBI submit");

      const auto result = wait_result(client);
      expect(result.error.empty() && !result.scores.empty(), "invalid CAMBI result " + result.error.detail);

      if (result.scores.front().unavailable != "libvmaf-unavailable") {
        expect(
            result.scores.size() == 2 && result.scores.front().side == "right" && result.scores.front().unavailable == "cambi-needs-216x216" && result.scores.back().side == "left" && result.scores.back().effective == "pq" &&
                result.device == "cpu",
            "independent CAMBI crop handling");
      }
    } else {
      for (const char* mode : {"vm-cambi-side", "vm-cambi-trc"}) {
        scenario(mode);

        Client client(metrics::parse({"cambi"}, {"roi=visible:nr-sides=left"}, {}, {path}));
        expect(client.submit(frames[0], frames[3], crop, why), "CAMBI validation submit");

        const auto result = wait_result(client);
        expect(result.error.detail.find("CAMBI") != string::npos && result.scores.empty(), "invalid CAMBI reply accepted");
      }
    }
  }

  // VMAF remains on the CPU even with a preferred learned accelerator.
  const auto options = metrics::parse({"vmaf"}, {"threads=2:device=cuda"}, {}, {path});
  Error error;

  if (!real) {
    for (const string mode : {"vm-chip", "vm-chip-old"}) {
      scenario(mode.c_str());

      Client client(metrics::parse({"hdr-chipqa"}, {"preload=on:nr-sides=right:device=cuda:threads=3"}, {}, {path}));
      const auto result = wait_result(client);
      expect(!result.id && result.error.empty() && (mode == "vm-chip" ? result.models.at("hdr-chipqa").device == "cpu" : result.models.empty()), "HDR-ChipQA preload capability");
    }

    scenario("vm-old");

    Client old(metrics::parse({"vmaf,cvvdp,hdr-chipqa,cambi"}, {"vmaf-distance=5h"}, {}, {path}));
    expect(old.submit(frames[0], frames[1], ctx, error), "old worker submit");

    const auto unavailable = wait_result(old);
    expect(unavailable.error.empty() && unavailable.scores.size() == 4, "missing older worker result");

    for (const auto& score : unavailable.scores) {
      expect(score.unavailable == "update-pixvqa", "older worker substituted another model");
    }

    for (const char* mode : {"vm-display", "vm-no-display"}) {
      scenario(mode);

      Client client(metrics::parse({"cvvdp"}, {"device=cpu"}, {}, {path}));
      expect(client.submit(frames[0], frames[1], ctx, error), "ColorVideoVDP metadata test submit");

      const auto reply = wait_result(client);
      expect(reply.error.detail.find("ColorVideoVDP") != string::npos && reply.scores.empty(), "invalid display accepted");
      expect(reply.cvvdp_display.empty() && !reply.has_model("cvvdp"), "rejected ColorVideoVDP metadata retained for export");
    }

    // A worker can introduce a model for a different geometry.
    ctx.region = {2, 1, 32, 32};

    for (const string mode : {"vm-missing", "vm-sdr", "vm-color", "vm-rate", "vm-hash", "vm-revision"}) {
      scenario(mode.c_str());

      Client client(options);
      expect(client.submit(frames[0], frames[1], ctx, error), "VMAF metadata test submit");

      const auto reply = wait_result(client);
      if (mode == "vm-revision") {
        expect(reply.error.empty() && reply.vmaf.model == "new-revision" && reply.scores.at(0).value == 105, "player assumed a particular VMAF revision or range");
      } else {
        expect(reply.error.detail.find("VMAF") != string::npos && reply.scores.empty(), "invalid VMAF metadata accepted");
        expect(reply.vmaf.model.empty(), "rejected VMAF metadata retained for export");
      }
    }
  } else {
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

      const auto& meta = frame.vmaf;

      expect(
          frame.device == "cpu" && meta.model == "hdr_vmaf_v1.1.8_3d0h" && meta.depth == 10 && meta.color_ref == "limited:bt2020:pq:bt2020nc" && meta.color_dist == meta.color_ref &&
              meta.sha256 == "10c9ad02b10ebf77507cf2ba5825c9b60d0a1d95c811e5f382085bb9f26103ad",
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
        expect(result.error.empty() && result.vmaf.sha256 == meta.sha256 && result.scores.size() == 1, "VMAF sequence response " + result.error.detail);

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
      expect(frame.error.empty() && frame.vmaf.model == "hdr_vmaf_v1.1.8_5d0h", "wrong VMAF viewing distance");
    }
  }

  for (auto*& f : frames) {
    av_frame_free(&f);
  }
}

void check_real(const string& path) {
  check_sequence(path, true);
  check_vmaf(path, true);
  check_golden48(path);
  check_levels(path);

  {
    Client client(metrics::parse({"psnr,simplevqa,xpsnr"}, {}, {}, {path}));
    submit(client, 64, true);

    const auto reply = success(client);
    expect(reply.scores.size() == 3, "missing mixed single-frame results");

    for (const auto& score : reply.scores) {
      expect(score.name == "psnr" ? score.perfect : score.unavailable == "requires-sequence", "single-frame request lost PSNR or the sequence-only diagnostic");
    }
  }

  Client client(metrics::parse({"psnr,ssim,msssim,vmaf"}, {"threads=2"}, {}, {path}));

  for (unsigned i = 1; i <= 2; ++i) {
    submit(client, 64, true);

    const auto reply = success(client);
    expect(reply.id == i && reply.device == "cpu" && reply.scores.size() == 4, "real CPU report");

    for (const auto& score : reply.scores) {
      if (score.name == "psnr") {
        expect(score.perfect, "perfect PSNR");
      } else if (score.name == "vmaf") {
        expect(score.unavailable == "unknown-cadence" || score.unavailable == "vmaf-needs-1080p-or-2160p", "invalid VMAF inputs");
      } else {
        expect(score.value > 0.99999, "identical pair similarity");
      }
    }
  }
}

void check_learned(const string& path) {
  scenario("golden-nr");

  {
    Client client(metrics::parse({"psnr,pu21-psnr,pu21-ssim,nr"}, {}, {}, {path}));
    submit_golden48(client, true);

    const auto reply = success(client);
    expect(reply.scores.size() == 5 && reply.scores[2].side == "left" && reply.scores[3].side == "right" && reply.scores[3].unavailable == "cvqa-not-configured" && reply.scores.back().perfect, "lost native result or NR setup diagnostic");
  }

  for (const string sides : {"both", "left", "right"}) {
    scenario("nr-ok");

    Client client(metrics::parse({"nr"}, {"nr-sides=" + sides + ":preload=on"}, {}, {path}));
    const auto preload = wait_result(client);
    expect(!preload.id && !preload.models.at("cvqa-hdr-nr").warm && preload.models.at("cvqa-hdr-nr").device == "cpu", "model not preloaded");

    for (int i = 0; i < 2; ++i) {
      submit_golden48(client, true);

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

    submit_golden48(client, true);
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
    submit_golden48(client, true);

    const auto result = wait_result(client);
    expect(result.error.detail.find("device") != string::npos && result.scores.empty(), "invalid device reply for " + test.requested);
  }

  scenario("nr-oom");

  {
    Client client(metrics::parse({"cvqa-hdr-nr"}, {}, {}, {path}));
    submit_golden48(client, true);

    const auto result = success(client);
    expect(result.scores.size() == 2 && result.scores[0].unavailable == "out-of-memory" && result.scores[1].value == 7.4, "failed side hid valid estimate");
  }

  for (const string mode : {"nr-region", "nr-transfer", "nr-duplicate", "nr-duplicate-load", "nr-nan"}) {
    scenario(mode.c_str());

    Client client(metrics::parse({"nr"}, {}, {}, {path}));
    submit_golden48(client, true);

    const auto result = wait_result(client);
    expect(!result.error.empty() && result.scores.empty(), mode + " accepted invalid NR negotiation or estimates");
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

  const auto selection = name == "extension" ? "probe-frame,probe-late,probe-side,probe-pool" : "psnr,xpsnr";
  auto options = metrics::parse({frame ? "cvqa-hdr-nr" : simple ? "simplevqa" : selection}, {"device=cpu:threads=1:export=" + format + (simple ? ":preload=on:nr-sides=right" : "")}, {}, {path});

  if (name == "extension") {
    const auto all = metrics::parse({"all"}, {}, {}, {}).expand(false, true);

    for (const auto& metric : options.selections) {
      expect(std::find(all.begin(), all.end(), metric) != all.end() && metrics::help().find(metric) != string::npos, "metric missing from all or help");
    }
  }

  if (name == "disabled") {
    options.qcs = false;
  }

  Client client(options);

  if (frame) {
    submit_golden48(client, true);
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

    expect(result.error.empty() && result.has_model("cvqa-hdr-nr"), "missing CVQA preload");
    expect(result.has_model("simplevqa") == (sides != "left"), "wrong SimpleVQA preload for " + sides);
  }
}

void check_fake(const string& path) {
  const Timeouts deadlines{milliseconds(750), milliseconds(500), milliseconds(500)};
  const auto options = metrics::parse({"psnr"}, {}, {}, {path});

  check_discovery();
  check_preload_inputs(path);
  check_sequence(path, false);
  check_learned(path);
  check_vmaf(path, false);

  scenario("golden48");
  check_golden48(path);

  for (const string mode : {"bad-clamp", "bad-domain"}) {
    scenario(mode.c_str());

    Client client(metrics::parse({"psnr,pu21-psnr,pu21-ssim"}, {}, {}, {path}), deadlines);
    submit_golden48(client);

    const auto failed = wait_result(client);
    const auto expected = mode == "bad-clamp" ? "invalid PU21 clamp" : "incompatible sample domain";
    expect(failed.scores.empty() && failed.error.detail.find(expected) != string::npos, "accepted invalid RGB48 response " + failed.error.detail);
  }

  {
    scenario("reuse");

    Client client(options);
    submit_golden48(client);
    expect(wait_result(client).error.detail.find("FIPC/3.1") != string::npos, "sent RGB48 to old worker");
  }

  {
    scenario("golden");

    Client client(metrics::parse({"psnr,ssim"}, {}, {}, {path}));
    submit(client, 2, true);

    const auto result = success(client);
    expect(result.scores.size() == 2 && result.scores[0].unavailable == "requires-22x22" && result.scores[1].perfect, "wrong golden scores");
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

  {
    scenario("capability");

    Client client(options);
    submit(client);
    expect(success(client).scores.at(0).value == 1, "unknown capability changed the exchange");
  }

  for (const string mode : {
           "silent",
           "old",
           "future",
           "oversized",
           "limits",

           "wrong-id",
           "wrong-plan",
           "wrong-index",
           "nan",
           "negative",
           "error-none",
           "bad-done",

           "exit",
           "stall",
           "inference",
           "cancel",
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
      SDL_Delay(50);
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
