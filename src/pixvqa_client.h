#pragma once

#include <SDL3/SDL_rect.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "metrics_options.h"
#include "pixvqa_picture.h"

struct AVFrame;

namespace pixvqa_ipc {

struct Timeouts {
  std::chrono::milliseconds startup{5000};
  std::chrono::milliseconds transfer{5000};
  std::chrono::milliseconds scoring{15000};
  std::chrono::milliseconds load{105000};
  std::chrono::milliseconds inference{105000};
};

struct FrameContext {
  SDL_Rect region{};
  size_t right_index{0};
  bool swapped{false};
  int64_t duration_us{0};
  ConversionFit fit{ConversionFit::Stretch};
  hdr_color::InputSettings left_settings{}, right_settings{};
  SDL_Rect left_visible{}, right_visible{};
};

struct Score {
  std::string name;
  double value{0};
  bool perfect{false};
  std::string unavailable;
  std::string clamp;
  std::string side, effective;
  double raw{0};
};

struct ModelInfo {
  std::string device, fallback, revision, checkpoint, profile, unavailable;
  bool warm{false};
  uint64_t rss{0}, allocated{0}, reserved{0};
};

struct Result {
  uint64_t id{0};  // zero is a preload report
  FrameContext context;
  fipc::Picture left, right;
  std::string left_key, right_key;
  std::string worker;
  std::string device;
  ModelInfo model;
  std::vector<Score> scores;
  std::string error;
};

class Client {
 public:
  explicit Client(metrics::Options options, Timeouts timeouts = {});
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Keeps independent AVFrame references until the exchange has finished.
  // Never waits for a preceding job, the subprocess or the scoring thread.
  bool submit(const AVFrame* left, const AVFrame* right, FrameContext context, std::string& error);
  bool poll(Result& result);
  void cancel();

 private:
  struct Job;
  void run();

  const metrics::Options options_;
  const Timeouts timeouts_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::unique_ptr<Job> job_;
  std::unique_ptr<Result> completed_, preload_;
  uint64_t next_id_{1};
  bool busy_{false};
  bool stop_{false};
  std::atomic<bool> interrupt_{false};
  std::thread thread_;
};

}  // namespace pixvqa_ipc
