#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>
extern "C" {
#include <libavutil/intreadwrite.h>
}
#include <stdexcept>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include "pixvqa_client.h"
#include "pixvqa_process.h"
#include "video_frame_buffer_pool.h"

namespace {
using namespace std::chrono;
using namespace pixvqa_ipc;
using Clock = steady_clock;

// Transport-only peer to isolate the cost of the pipes.
int sink() {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif

  std::cout << "ready" << std::endl;

  char buffer[65536];
  std::string line;

  while (std::getline(std::cin, line) && line != "FIPC/3 QUIT") {
    size_t left = std::stoul(line);

    while (left) {
      auto size = std::min(sizeof(buffer), left);
      if (!std::cin.read(buffer, size)) {
        return 1;
      }

      left -= size;
    }

    std::cout << "ack" << std::endl;
  }

  return 0;
}

template <class Run>
void measure(const std::string& name, size_t pair_size, int repeats, Run run) {
  const auto start = Clock::now();

  run();

  const auto warm = Clock::now();
  std::vector<double> timings;

  for (int i = 0; i < repeats; ++i) {
    const auto t = Clock::now();

    run();
    timings.push_back(duration<double, std::milli>(Clock::now() - t).count());
  }

  const double first = duration<double>(warm - start).count();
  const double average = duration<double>(Clock::now() - warm).count() / repeats;

  std::sort(timings.begin(), timings.end());
  std::printf("%-26s first %7.1f ms, warm mean (%2d) %7.1f ms, p95 %7.1f ms, %6.1f pairs/s, %.2f GB/s\n", name.c_str(), first * 1000, repeats, average * 1000, timings[(95 * repeats + 99) / 100 - 1], 1 / average, pair_size / average / 1e9);
}

void benchmark(const char* self, const char* worker, int w, int h, bool nr, bool vmaf) {
  std::cout << w << "x" << h << std::endl;

  for (int bytes : {3, 6}) {
    if (nr || vmaf) {
      break;
    }

    const Process::Deadline unlimited{Clock::time_point::max()};
    Process process(unlimited);
    const std::vector<uint8_t> rgb(size_t(w) * h * bytes, 128);

    measure(bytes == 3 ? "pipe RGB24" : "pipe RGB48 volume", 2 * rgb.size(), 20, [&] {
      const auto deadline = Clock::now() + seconds(10);

      if (!process.running()) {
        process.open(self, false);

        if (process.line(deadline) != "ready") {
          throw std::runtime_error("sink startup");
        }
      }

      process.send(std::to_string(2 * rgb.size()) + "\n", deadline);
      process.write(rgb.data(), rgb.size(), seconds(10));
      process.write(rgb.data(), rgb.size(), seconds(10));

      if (process.line(deadline) != "ack") {
        throw std::runtime_error("sink ack");
      }
    });
  }

  for (const bool hdr : {false, true}) {
    VideoFrameBufferPool pool;
    AVFrame* a = av_frame_alloc();
    AVFrame* b = av_frame_alloc();

    const auto format = hdr ? AV_PIX_FMT_RGB48LE : AV_PIX_FMT_RGB24;

    for (auto* f : {a, b}) {
      pool.allocate(f, w, h, format);
      f->width = w;
      f->height = h;
      f->format = format;
      f->color_range = AVCOL_RANGE_JPEG;
      f->color_primaries = hdr ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
      f->color_trc = hdr ? (f == a ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084) : AVCOL_TRC_BT709;

      if (hdr) {
        for (int y = 0; y < h; ++y) {
          auto* row = f->data[0] + y * f->linesize[0];

          for (int c = 0; c < w * 3; ++c) {
            AV_WL16(row + 2 * c, static_cast<uint16_t>(c * 1123 + y * 223 + (f == a ? 100 : 105)));
          }
        }
      } else {
        std::memset(f->buf[0]->data, f == a ? 100 : 105, f->buf[0]->size);
      }
    }

    std::vector<std::string> selections = hdr ? std::vector<std::string>{"pu21-psnr", "pu21"} : std::vector<std::string>{"psnr", "psnr,ssim,msssim"};

    if (nr) {
      selections = hdr ? std::vector<std::string>{"pq", "hlg"} : std::vector<std::string>{"sdr"};
    }

    if (vmaf) {
      selections = {"vmaf"};
    }

    FrameContext context;
    context.region = {0, 0, w, h};
    context.duration_us = 33333;
    context.rate = {30, 1, 1};

    for (const auto& selection : selections) {
      if (nr && hdr) {
        a->color_trc = b->color_trc = selection == "hlg" ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084;
      }

      Client client(metrics::parse({nr ? "nr" : selection}, {}, {}, {worker}));
      std::vector<double> submission;
      const int samples = nr ? 40 : 20;
      const auto label = nr ? "cvqa-hdr-nr " + selection : vmaf ? (hdr ? "vmaf hdr" : "vmaf sdr") : selection;

      measure(label, size_t(w) * h * (hdr ? 12 : 6), samples, [&] {
        Error error;
        const auto start = Clock::now();

        if (!client.submit(a, b, context, error)) {
          throw std::runtime_error(error.detail);
        }

        submission.push_back(duration<double, std::micro>(Clock::now() - start).count());

        Result result;

        while (!client.poll(result)) {
          SDL_Delay(1);
        }

        if (!result.error.empty()) {
          throw std::runtime_error(result.error.detail);
        }

        if (vmaf && (result.scores.size() != 1 || result.scores.front().metric.name != "vmaf")) {
          throw std::runtime_error("expected a VMAF score, check the installed worker");
        }

        if (nr && (result.scores.size() != 2 || !result.models.count("cvqa-hdr-nr"))) {
          throw std::runtime_error("expected two estimates, check CVQA setup");
        }

        if (nr && submission.size() == 1) {
          std::cout << "  CVQA device=" << result.models.at("cvqa-hdr-nr").device << std::endl;
        }

        for (const auto& score : result.scores) {
          if (!score.unavailable.empty()) {
            throw std::runtime_error(score.unavailable);
          }
        }
      });

      std::sort(submission.begin() + 1, submission.end());
      std::printf("  frame submission only, first %.1f us, warm p95 %.1f us\n", submission.front(), submission[samples * 95 / 100]);
    }

    av_frame_free(&a);
    av_frame_free(&b);
  }
}
}  // namespace

int main(int argc, char** argv) {
  const bool nr = argc == 3 && std::string(argv[2]) == "--nr";
  const bool vmaf = argc == 3 && std::string(argv[2]) == "--vmaf";

  if (argc != 2 && !nr && !vmaf) {
    return 2;
  }

  if (std::string(argv[1]) == "--frame-ipc-worker") {
    return sink();
  }

  if (!SDL_Init(0)) {
    return 1;
  }

  try {
    benchmark(argv[0], argv[1], 1920, 1080, nr, vmaf);
    benchmark(argv[0], argv[1], 3840, 2160, nr, vmaf);
  } catch (const std::exception& e) {
    std::cerr << "Benchmark failed: " << e.what() << std::endl;
    return 1;
  }

  SDL_Quit();
}
