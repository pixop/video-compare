#pragma once

#include <memory>
#include "metrics_history.h"

class Display;
struct VideoCompareConfig;

namespace metrics {

// Lives on VideoCompare's event loop. Only the client thread owns the pipes.
class Jobs {
 public:
  Jobs(const VideoCompareConfig& config, Display& display);
  void process_request(const AVFrame* left, const AVFrame* right, size_t right_index, int64_t duration_us,
                       const History::Position* position = nullptr);
  void input(const Window& window, size_t right_index, bool seeking, bool unseekable);
  // True holds media advancement until the worker consumes another pair.
  bool pump(const Window& window, bool eof);
  void poll();

 private:
  using Mode = pixvqa_ipc::Mode;
  struct Capture {
    bool open{false}, regular{true}, unseekable{false};
    uint64_t first{0}, next{0};
    int64_t origin{0};
    fipc::Rate rate{};
    double seconds{0};
  };
  void start_client(const AVFrame* left, const AVFrame* right);
  void report_problem(const std::string& reason);
  void cancel(const std::string& reason);
  void busy();
  void progress(const std::string& status);
  bool prepare(const AVFrame* left, const AVFrame* right, size_t right_index, pixvqa_ipc::FrameContext& context);
  const VideoCompareConfig& config_;
  Display& display_;
  std::unique_ptr<pixvqa_ipc::Client> client_;
  pixvqa_ipc::FrameContext context_{};
  Capture capture_{};
  size_t buffer_count_{0};
  bool preload_pending_{false}, preloading_{false}, pending_{false}, discarded_{false}, fast_alignment_{false};
  uint64_t last_progress_{0};
  std::string last_status_;
};

}  // namespace metrics
