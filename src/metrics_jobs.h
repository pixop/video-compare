#pragma once

#include <memory>
#include "pixvqa_client.h"

class Display;
struct VideoCompareConfig;

namespace metrics {

// Lives on VideoCompare's event loop. Only the client thread owns the pipes.
class Jobs {
 public:
  Jobs(const VideoCompareConfig& config, Display& display);
  void process_request(const AVFrame* left, const AVFrame* right, size_t right_index, int64_t duration_us);
  void poll();

 private:
  void start_client();
  void report_problem(const std::string& reason);
  const VideoCompareConfig& config_;
  Display& display_;
  std::unique_ptr<pixvqa_ipc::Client> client_;
};

}  // namespace metrics
