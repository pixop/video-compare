#pragma once

#include <functional>
#include <memory>
#include <vector>
#include "core_types.h"
#include "metrics_history.h"

class Display;
struct VideoCompareConfig;

namespace metrics {

// A read-only view of one buffered picture and the current playback clock.
// Borrowed pointers expire when the event loop next advances the buffer.
struct BufferView {
  const AVFrame* frame;
  size_t count;
  int64_t pts, delta, tick, shift;
};

// Lives on VideoCompare's event loop. Only the client thread owns the pipes.
class Jobs {
 public:
  using Lookup = std::function<BufferView(const Side&, size_t)>;

  Jobs(const VideoCompareConfig& config, Display& display, Lookup lookup);
  void reset();
  void input(size_t right_index, bool seeking, bool unseekable);

  bool capturing() const { return capture_.open; }

  // Wait for space only while streaming a timed capture.
  bool hold_playback();
  void update(bool stored, bool synchronized, bool eof);
  void displayed(size_t offset, const AVFrame* left, const AVFrame* right, int64_t duration_us);

 private:
  Window window() const;
  void finalize();
  void measure_frame(const AVFrame* left, const AVFrame* right, int64_t duration_us, const History::Position* position);
  bool pump(bool eof);
  void poll();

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
  void report_failure(const pixvqa_ipc::Error& error);
  void cancel(const std::string& reason = {});
  void busy();

  enum class Activity { Measuring, Paused, Waiting };
  void progress(Activity activity = Activity::Measuring);
  bool prepare(const AVFrame* left, const AVFrame* right, pixvqa_ipc::FrameContext& context);

  const VideoCompareConfig& config_;
  Display& display_;
  Lookup lookup_;

  std::vector<History> histories_;
  size_t right_index_{0};

  std::unique_ptr<pixvqa_ipc::Client> client_;
  pixvqa_ipc::FrameContext context_{};
  Capture capture_{};
  size_t buffer_count_{0};
  bool preload_pending_{false}, preloading_{false}, pending_{false}, discarded_{false}, fast_alignment_{false};

  uint64_t last_progress_{0};
  std::string last_status_;
};

}  // namespace metrics
