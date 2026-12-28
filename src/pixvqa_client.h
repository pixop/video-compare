#pragma once

#include <SDL3/SDL_rect.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "metrics_options.h"
#include "pixvqa/fipc_sequence.hpp"
#include "pixvqa_error.h"
#include "pixvqa_picture.h"

struct AVFrame;

namespace pixvqa_ipc {

// Only used for preloading. Each job negotiates its own pictures and crops.
struct PreloadInputs {
  fipc::Picture left, right;
};

struct Timeouts {
  std::chrono::milliseconds startup{5000};
  std::chrono::milliseconds transfer{5000};
  std::chrono::milliseconds scoring{15000};
  std::chrono::milliseconds load{105000};
  std::chrono::milliseconds inference{105000};
  std::chrono::milliseconds cancel{2000};
};

enum class Mode { Frame, Buffer, Capture };
enum class Stage { Idle, Connecting, Loading, Scoring, Finishing, Exporting, Publishing };

// A view is borrowed only during submission. Capture time is on the
// synchronized timeline and independent of display order or redraws.
struct PairView {
  const AVFrame* left;
  const AVFrame* right;
  int64_t pts, duration, shift;
};

struct Timing {
  int64_t pts, duration, shift, left_pts, right_pts;
  int left_generation, right_generation;
};

struct FrameContext {
  SDL_Rect region{};
  size_t right_index{0};
  bool swapped{false};
  int64_t duration_us{0};
  ConversionFit fit{ConversionFit::Stretch};

  hdr_color::InputSettings left_settings{}, right_settings{};
  SDL_Rect left_visible{}, right_visible{};

  Mode mode{Mode::Frame};
  fipc::Rate rate{};
  std::string left_file, right_file;  // frozen visual order, only basenames are exported
};

struct Sample {
  uint64_t index;
  double value, raw;
  bool perfect;
};

struct FailedSample {
  uint64_t index;
  std::string reason;
};

struct Score {
  std::string name;
  double value{0};
  bool perfect{false};
  std::string unavailable;
  std::string clamp;
  std::string side, effective;
  double raw{0};

  // Companion estimate for a pooled CVQA result. Zero height means the
  // worker did not negotiate MOS. Never substitute this value for QCS.
  int mos_height{0};
  double estimated_mos{0};
  std::string mos_method, mos_version, mos_unavailable;

  std::vector<Sample> samples;
  std::vector<FailedSample> failures;
  bool windows{false};  // SimpleVQA regression trace, as opposed to a legacy pooled-only score.
  uint64_t excluded{0}, worst_index{0}, spatial_samples{0};

  double minimum{0}, qcs{0};
  bool minimum_perfect{false};
  fipc::Bounds bounds{};
  std::string qcs_unavailable, sample_error;

  bool pooled_only() const { return fipc::pooled_only(name, windows); }

  bool supports_qcs() const { return fipc::supports_qcs(name, windows); }

  bool frame_estimate() const { return fipc::contract(name).frame_estimate; }

  const char* kind(Mode mode) const;
  const char* pooling() const;
};

struct ModelInfo {
  std::string device, fallback, revision, checkpoint, profile, unavailable;
  bool warm{false};
  uint64_t rss{0}, allocated{0}, reserved{0};
};

struct VmafInfo {
  std::string model, sha256, version, commit, zimg, color_ref, color_dist;
  int depth{0};
};

struct CambiInfo {
  std::string version, commit, zimg;
  int depth{0};
};

struct Dimensions {
  int width{0}, height{0};
};

struct Result {
  uint64_t id{0};  // zero is a preload report
  FrameContext context;

  fipc::Picture left, right;
  std::string left_key, right_key;
  Dimensions canvas, left_source, right_source;
  Timing first{};

  std::string worker, protocol, version, build;
  bool qcs_enabled{false};
  std::string qcs_ranges;
  std::string simple_sampling;  // fixed, native, legacy or empty if not requested
  fipc::SimpleSchedule simple;

  std::string device;
  std::map<std::string, ModelInfo> models;  // FIPC metric name -> load or preload outcome
  std::string cvvdp_display;
  VmafInfo vmaf;
  CambiInfo cambi;

  std::vector<Score> scores;
  std::vector<Timing> timeline;
  uint64_t span_us{0};
  bool short_eof{false};
  uint64_t submitted{0}, processed{0};

  Error error;
  std::string export_error;
  std::vector<std::string> files;

  bool has_model(const std::string& metric) const { return models.count(metric) != 0; }

  std::string effective_transfer(const Score& score) const;
  bool experimental(const Score& score) const;
  const char* status() const;
};

class Client {
 public:
  explicit Client(metrics::Options options, Timeouts timeouts = {}, PreloadInputs inputs = {});
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Keeps independent AVFrame references until the exchange has finished.
  // Never waits for a preceding job, the subprocess or the scoring thread.
  bool submit(const AVFrame* left, const AVFrame* right, FrameContext context, Error& error);
  bool submit(const PairView& pair, FrameContext context, Error& error);

  // A buffer snapshot is sealed at submission. A live capture starts
  // with one pair and can accept at most two additional unconsumed pairs.
  bool sequence(const std::vector<PairView>& pairs, FrameContext context, Error& error);
  bool has_credit();
  bool append(const PairView& pair, Error& error);
  void finish(bool short_eof);

  size_t processed() const { return processed_.load(); }

  static constexpr size_t max_sequence_pairs = 100000;
  bool poll(Result& result);
  bool cancel();

  Stage stage() const { return stage_.load(); }

  uint64_t last_id() const { return next_id_ - 1; }  // submission thread only

 private:
  struct Job;
  bool start(const std::vector<PairView>& pairs, FrameContext context, Error& error);
  void run(const PreloadInputs& inputs);

  const metrics::Options options_;
  const Timeouts timeouts_;

  std::mutex mutex_;
  std::condition_variable wake_;
  std::unique_ptr<Job> job_;
  std::unique_ptr<Result> completed_, preload_;
  uint64_t next_id_{1};

  bool busy_{false};
  bool stop_{false};
  std::atomic<size_t> processed_{0};
  std::atomic<Stage> stage_{Stage::Idle};

  std::atomic<bool> cancelled_{false};
  std::atomic<std::chrono::steady_clock::time_point> interrupt_at_{std::chrono::steady_clock::time_point::max()};
  std::thread thread_;
};

}  // namespace pixvqa_ipc
