#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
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

// Transport-only peer. RGB48 here measures the byte volume, with no claim
// about RGB48 scoring or HDR support in the production protocol.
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
      if (!std::cin.read(buffer, size)) return 1;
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
  for (int i = 0; i < repeats; ++i) run();
  const double first = duration<double>(warm - start).count();
  const double average = duration<double>(Clock::now() - warm).count() / repeats;
  std::printf("%-26s first %7.1f ms, warm mean (%2d) %7.1f ms, %6.1f pairs/s, %.2f GB/s\n",
              name.c_str(), first * 1000, repeats, average * 1000, 1 / average, pair_size / average / 1e9);
}

void benchmark(const char* self, const char* worker, int w, int h) {
  std::cout << w << "x" << h << std::endl;
  for (int bytes : {3, 6}) {
    const std::atomic<bool> stop{false};
    Process process(stop);
    const std::vector<uint8_t> rgb(size_t(w) * h * bytes, 128);
    measure(bytes == 3 ? "pipe RGB24" : "pipe RGB48 volume", 2 * rgb.size(), 20, [&] {
      const auto deadline = Clock::now() + seconds(10);
      if (!process.running()) {
        process.open(self);
        if (process.line(deadline) != "ready") throw std::runtime_error("sink startup");
      }
      process.send(std::to_string(2 * rgb.size()) + "\n", deadline);
      process.write(rgb.data(), rgb.size(), seconds(10));
      process.write(rgb.data(), rgb.size(), seconds(10));
      if (process.line(deadline) != "ack") throw std::runtime_error("sink ack");
    });
  }

  VideoFrameBufferPool pool;
  AVFrame* a = av_frame_alloc();
  AVFrame* b = av_frame_alloc();
  for (auto* f : {a, b}) {
    pool.allocate(f, w, h, AV_PIX_FMT_RGB24);
    f->width = w;
    f->height = h;
    f->format = AV_PIX_FMT_RGB24;
    std::memset(f->buf[0]->data, f == a ? 100 : 105, f->buf[0]->size);
  }
  for (const char* selection : {"psnr", "psnr,ssim,msssim"}) {
    Client client(metrics::parse({selection}, {}, {}, {worker}));
    measure(selection, size_t(w) * h * 6, 5, [&] {
      std::string error;
      if (!client.submit(a, b, {{0, 0, w, h}, 0, false, 33333}, error)) throw std::runtime_error(error);
      Result result;
      while (!client.poll(result)) SDL_Delay(1);
      if (!result.error.empty()) throw std::runtime_error(result.error);
      for (const auto& score : result.scores) {
        if (!score.unavailable.empty()) throw std::runtime_error(score.unavailable);
      }
    });
  }
  av_frame_free(&a);
  av_frame_free(&b);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  if (std::string(argv[1]) == "--frame-ipc-worker") return sink();
  if (!SDL_Init(0)) return 1;
  try {
    benchmark(argv[0], argv[1], 1920, 1080);
    benchmark(argv[0], argv[1], 3840, 2160);
  } catch (const std::exception& e) {
    std::cerr << "Benchmark failed: " << e.what() << std::endl;
    return 1;
  }
  SDL_Quit();
}
