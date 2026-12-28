#include "metrics_jobs.h"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <sstream>
#include "config.h"
#include "conversion_geometry.h"
#include "ffmpeg.h"
#include "frame_metadata.h"
#include "metrics_output.h"

namespace metrics {
namespace {

bool same_rate(fipc::Rate a, fipc::Rate b) {
  return a.num == b.num && a.den == b.den && a.tick_us == b.tick_us;
}

double elapsed_seconds(int64_t pts, int64_t origin) {
  return static_cast<double>(uint64_t(pts) - uint64_t(origin)) / 1000000.0;
}

bool covered(const History::Position& pos, uint64_t frames, bool regular, double duration, int64_t origin) {
  return regular ? pos.rate.seconds(frames) >= duration : elapsed_seconds(pos.pts, origin) + std::max<int64_t>(0, pos.duration) / 1000000.0 >= duration;
}

}  // namespace

Jobs::Jobs(const VideoCompareConfig& config, Display& display, Lookup lookup) : config_(config), display_(display), lookup_(std::move(lookup)), histories_(config.right_videos.size()) {
  if (config.verbose) {
    std::cout << "PixVQA requested";

    for (const auto& name : config.metrics.selections) {
      std::cout << " " << name;
    }

    std::cout << ", device=" << config.metrics.device << ", threads=" << config.metrics.threads << std::endl;
  }

  preload_pending_ = config.metrics.preload;
}

Window Jobs::window() const {
  return {histories_[right_index_], [this](size_t offset) { return std::make_pair(lookup_(LEFT, offset).frame, lookup_(Side::Right(right_index_), offset).frame); }};
}

void Jobs::reset() {
  for (auto& history : histories_) {
    history.clear();
  }
}

// Match the slowest filtered clock without changing playback timestamps.
// A time multiplier applies only to the right inputs.
void Jobs::finalize() {
  const auto left = lookup_(LEFT, 0);
  if (!left.frame) {
    return;
  }

  auto clock = left;
  AVRational rate = FrameMetadata::get_frame_rate(left.frame);
  const auto multiplier = config_.time_shift.multiplier;
  bool right_clock = false;

  for (size_t i = 0; i < histories_.size() && rate.num > 0 && rate.den > 0; ++i) {
    const auto right = lookup_(Side::Right(i), 0);
    if (!right.frame) {
      return;
    }

    const auto candidate = av_mul_q(FrameMetadata::get_frame_rate(right.frame), multiplier);

    if (candidate.num <= 0 || candidate.den <= 0 || av_cmp_q(candidate, rate) < 0) {
      rate = candidate;
      clock = right;
      right_clock = true;
    }
  }

  if (rate.num <= 0 || rate.den <= 0) {
    rate = {0, 1};
    clock = left;
    right_clock = false;
  }

  const fipc::Rate cadence{uint64_t(rate.num), uint64_t(rate.den), uint64_t(std::max<int64_t>(1, std::min<int64_t>(1000000, clock.tick)))};
  int64_t duration = FrameMetadata::source_duration(clock.frame);

  if (duration > 0 && right_clock) {
    duration = av_rescale(duration, multiplier.den, multiplier.num);
  }

  if (duration <= 0) {
    duration = rate.num ? av_rescale_q(1, av_inv_q(rate), AV_R_MICROSECONDS) : clock.delta;
  }

  for (size_t i = 0; i < histories_.size(); ++i) {
    const auto right = lookup_(Side::Right(i), 0);

    if (right.frame) {
      histories_[i].finalize(left.frame, right.frame, clock.pts, duration, right.shift, cadence);
    }
  }
}

bool Jobs::hold_playback() {
  return capturing() && pump(false);
}

void Jobs::update(bool stored, bool synchronized, bool eof) {
  if (stored) {
    const auto left_count = lookup_(LEFT, 0).count;

    for (size_t i = 0; i < histories_.size(); ++i) {
      histories_[i].advance(std::min(left_count, lookup_(Side::Right(i), 0).count));
    }
  }

  // Record synchronized positions even when a refresh is skipped.
  if (synchronized && !histories_[right_index_].finalized()) {
    finalize();
  }

  pump(eof);
}

void Jobs::displayed(size_t offset, const AVFrame* left, const AVFrame* right, int64_t duration_us) {
  auto& history = histories_[right_index_];
  history.displayed(offset);

  if (display_.metrics_request() == Display::MetricsRequest::Frame) {
    measure_frame(left, right, duration_us, history.get(history.displayed()));
  }
}

void Jobs::report_problem(const std::string& reason) {
  std::cerr << reason << std::endl;
  display_.set_pending_message(reason);
}

void Jobs::report_failure(const pixvqa_ipc::Error& error) {
  if (config_.verbose) {
    std::cerr << "PixVQA: " << error.detail << std::endl;
  }

  report_problem(failure_message(error.code));
}

void Jobs::start_client(const AVFrame* left, const AVFrame* right) {
  preload_pending_ = false;

  try {
    auto options = config_.metrics;
    options.worker_diagnostics = config_.verbose;

    pixvqa_ipc::ModelEligibility eligible{};

    if (options.preload && options.sequence_nr()) {
      // Filtering and tone mapping can change the transfer. Resolve it
      // from the first displayed pair before starting a Python process.
      const auto a = pixvqa_ipc::describe_picture(*left, config_.conversion_fit, {}, nullptr);
      const auto b = pixvqa_ipc::describe_picture(*right, config_.conversion_fit, {}, nullptr);
      const bool l = options.nr_sides != Sides::Right && fipc::nr_error(a, a.rgb_depth, {}).empty();
      const bool r = options.nr_sides != Sides::Left && fipc::nr_error(b, b.rgb_depth, {}).empty();

      eligible.cvqa = l || r;
      eligible.simple = (l && !a.hdr()) || (r && !b.hdr());
      eligible.hdr = a.hdr() || b.hdr();
    }

    client_ = std::make_unique<pixvqa_ipc::Client>(std::move(options), pixvqa_ipc::Timeouts{}, eligible);
    preloading_ = config_.metrics.preload;

    if (preloading_) {
      progress();
    }
  } catch (const std::exception& e) {
    report_failure({pixvqa_ipc::ErrorCode::Other, e.what()});
  }
}

void Jobs::measure_frame(const AVFrame* left, const AVFrame* right, int64_t duration_us, const History::Position* position) {
  display_.clear_metrics_request();

  const auto& options = config_.metrics;

  if (!left || !right) {
    return report_problem("No synchronized frames available");
  }

  if (pending_) {
    return busy();
  }

  const bool swapped = display_.get_swap_left_right();
  const auto* clock = swapped ? right : left;

  const pixvqa_ipc::PairView pair{left, right, position ? position->pts : clock->pts, position ? position->duration : duration_us, position ? position->shift : 0};

  if (options.requires_sequence()) {
    report_problem("Use Ctrl+M for the buffer or Alt+M for a timed capture");
  } else {
    pixvqa_ipc::FrameContext ctx;
    ctx.duration_us = pair.duration;

    if (position) {
      ctx.rate = position->rate;
    }

    if (prepare(left, right, ctx)) {
      pixvqa_ipc::Error error;

      if (client_->submit(pair, ctx, error)) {
        pending_ = true;
        context_ = ctx;

        last_status_.clear();
        progress();
      } else {
        report_failure(error);
      }
    }
  }

  if (options.builtin && config_.verbose) {
    std::cout << (config_.native_hdr ? "Built-in PQ luminance" : "Built-in VMAF reference=visual-right test=visual-left");

    if (pending_) {
      std::cout << " job=" << client_->last_id();
    }

    std::cout << " pts-us=" << pair.pts << " left-key=" << FrameMetadata::make_frame_key(left) << " right-key=" << FrameMetadata::make_frame_key(right) << std::endl;
  }

  if (options.builtin) {
    display_.print_builtin_metrics(left, right);
  }
}

bool Jobs::prepare(const AVFrame* left, const AVFrame* right, pixvqa_ipc::FrameContext& ctx) {
  const auto& options = config_.metrics;
  const auto requested = options.roi == Region::Full ? SDL_Rect{0, 0, left->width, left->height} : display_.get_visible_roi_in_single_frame_coordinates();
  const auto roi = common_content_in_canvas(
      config_.conversion_fit,
      left->width,
      left->height,
      FrameMetadata::get_original_width(left, left->width),
      FrameMetadata::get_original_height(left, left->height),
      FrameMetadata::get_original_width(right, right->width),
      FrameMetadata::get_original_height(right, right->height),
      {requested.x, requested.y, requested.w, requested.h});

  if (roi.empty() && !(ctx.mode == Mode::Frame ? options.frame_nr() : options.sequence_nr())) {
    report_problem("The pictures do not overlap");
    return false;
  }

  if (!client_) {
    start_client(left, right);
  }

  if (!client_) {
    return false;
  }

  ctx.region = {roi.x, roi.y, roi.width, roi.height};
  ctx.right_index = right_index_;
  ctx.swapped = display_.get_swap_left_right();
  ctx.fit = config_.conversion_fit;

  const auto& rendition = config_.right_videos.at(right_index_);
  ctx.left_settings = ctx.swapped ? rendition.hdr : config_.left.hdr;
  ctx.right_settings = ctx.swapped ? config_.left.hdr : rendition.hdr;

  if (options.export_format != Export::Off) {
    ctx.left_file = ctx.swapped ? rendition.file_name : config_.left.file_name;
    ctx.right_file = ctx.swapped ? config_.left.file_name : rendition.file_name;
  }

  if (options.roi == Region::Visible) {
    const auto visible = display_.get_visible_rois_in_single_frame_coordinates();
    ctx.left_visible = visible.first;
    ctx.right_visible = visible.second;
  }

  return true;
}

void Jobs::cancel(const std::string& reason) {
  if (!pending_ || discarded_) {
    return;
  }
  if (!client_->cancel()) {
    return;
  }

  discarded_ = true;
  capture_.open = false;

  std::string message = context_.mode == Mode::Buffer ? "Buffer analysis cancelled" : "Capture cancelled";

  if (!reason.empty()) {
    message += ". " + reason;
  }

  std::cout << message << std::endl;

  display_.set_pending_message(message);
}

void Jobs::input(size_t right_index, bool seeking, bool unseekable) {
  right_index_ = right_index;

  const auto request = display_.metrics_request();

  if (!preload_pending_ && !pending_ && request == Display::MetricsRequest::None) {
    return poll();
  }

  const auto window = this->window();
  const bool swapped = display_.get_swap_left_right();

  if (preload_pending_ && !seeking) {
    pixvqa_ipc::PairView pair;

    if (window.read(window.history.displayed(), swapped, pair)) {
      start_client(pair.left, pair.right);
    }
  }

  if (pending_ && context_.mode == Mode::Capture && (seeking || context_.right_index != right_index || context_.swapped != swapped || fast_alignment_ != display_.get_fast_input_alignment())) {
    cancel("The comparison changed.");
  }

  if (request == Display::MetricsRequest::None || request == Display::MetricsRequest::Frame) {
    poll();

    if (!seeking && request == Display::MetricsRequest::Frame) {
      pixvqa_ipc::PairView pair;
      const auto serial = window.history.displayed();

      const auto* position = window.history.get(serial);

      if (position && window.read(serial, swapped, pair)) {
        measure_frame(pair.left, pair.right, pair.duration, position);
      }
    }

    return;
  }

  display_.clear_metrics_request();

  const auto mode = request == Display::MetricsRequest::Buffer ? Mode::Buffer : Mode::Capture;

  if (pending_ && context_.mode == mode) {
    cancel();
    poll();
    return;
  }

  poll();

  if (pending_) {
    return busy();
  }

  if (seeking) {
    return report_problem("Wait for the seek to finish");
  }

  const auto& history = window.history;
  const auto first = mode == Mode::Buffer ? history.oldest() : history.displayed();
  const auto last = mode == Mode::Buffer ? history.newest() : first;
  const auto* start = history.get(first);

  if (!start) {
    return report_problem("No synchronized frames at this position");
  }

  if (last - first >= pixvqa_ipc::Client::max_sequence_pairs) {
    return report_problem("Buffer too large. Try Alt+M or a smaller buffer.");
  }

  if (mode == Mode::Capture && start->pts == INT64_MIN) {
    return report_problem("Timed capture requires video timestamps");
  }

  std::vector<pixvqa_ipc::PairView> pairs;

  for (auto serial = first; serial <= last; ++serial) {
    const auto* pos = history.get(serial);
    if (!pos || !same_rate(start->rate, pos->rate)) {
      return report_problem("Frame rate changed in the buffer");
    }

    pairs.emplace_back();

    if (!window.read(serial, swapped, pairs.back())) {
      return report_problem("Frames are no longer in the buffer");
    }
  }

  pixvqa_ipc::FrameContext ctx;
  ctx.mode = mode;
  ctx.rate = start->rate;

  if (!prepare(pairs.front().left, pairs.front().right, ctx)) {
    return;
  }

  pixvqa_ipc::Error error;
  if (!client_->sequence(pairs, ctx, error)) {
    return report_failure(error);
  }

  pending_ = true;
  context_ = ctx;
  fast_alignment_ = display_.get_fast_input_alignment();

  last_status_.clear();
  capture_ = {};
  buffer_count_ = pairs.size();

  if (mode == Mode::Capture) {
    capture_ = {true, start->rate.num != 0, unseekable, first, first + 1, start->pts, start->rate};
    capture_.seconds = capture_.regular ? start->rate.seconds(1) : std::max<int64_t>(0, start->duration) / 1000000.0;

    if (covered(*start, 1, capture_.regular, config_.metrics.duration, start->pts)) {
      client_->finish(false);
      capture_.open = false;
    }
  }

  progress();
}

void Jobs::busy() {
  report_problem(context_.mode == Mode::Buffer ? "Measuring buffer. Press Ctrl+M to cancel." : context_.mode == Mode::Capture ? "Capture in progress. Press Alt+M to cancel." : "Measuring frame");
  last_progress_ = SDL_GetTicks();
}

void Jobs::progress(Activity activity) {
  using pixvqa_ipc::Stage;

  const auto stage = client_->stage();
  const auto now = SDL_GetTicks();
  const bool buffer = pending_ && context_.mode == Mode::Buffer;
  const bool capture = pending_ && context_.mode == Mode::Capture;
  const bool saving = stage == Stage::Exporting || stage == Stage::Publishing;
  const bool paused = capture && activity == Activity::Paused && stage == Stage::Scoring;
  const char* status = "Measuring frame";

  if (saving) {
    status = "Saving metrics";
  } else if (stage == Stage::Loading) {
    status = "Loading models";
  } else if (stage == Stage::Connecting || !pending_) {
    status = "Starting PixVQA";
  } else if (paused) {
    status = "Capture paused";
  } else if (activity == Activity::Waiting) {
    status = "Waiting for PixVQA";
  } else if (buffer) {
    status = "Measuring buffer";
  } else if (capture) {
    status = capture_.open ? "Capturing" : "Measuring capture";
  }

  if (!last_status_.empty() && now - last_progress_ < (status == last_status_ ? 750u : 150u)) {
    return;
  }

  std::ostringstream line;
  line << status;

  if (stage == Stage::Scoring) {
    if (capture) {
      line << "  " << std::setprecision(3) << capture_.seconds << "/" << config_.metrics.duration << " s";
    }

    if (buffer) {
      line << "  " << client_->processed() << "/" << buffer_count_ << " frames";
    }
  }

  if ((buffer || capture) && stage != Stage::Publishing) {
    line << '\n';

    if (paused) {
      line << "Space to play  ";
    }

    line << (buffer ? "Ctrl+M" : "Alt+M") << " to cancel";
  }

  display_.set_pending_message(line.str());

  if (config_.verbose && status != last_status_) {
    std::cout << "PixVQA: " << status << std::endl;
  }

  last_status_ = status;
  last_progress_ = now;
}

bool Jobs::pump(bool eof) {
  if (!pending_ || discarded_ || context_.mode == Mode::Frame) {
    return false;
  }

  auto& capture = capture_;

  if (!capture.open) {
    progress();
    return false;
  }

  const auto window = this->window();
  const auto duration = config_.metrics.duration;

  while (capture.next <= window.history.newest()) {
    if (!client_->has_credit()) {
      progress(Activity::Waiting);
      return true;
    }

    const auto* pos = window.history.get(capture.next);
    pixvqa_ipc::PairView pair;

    if (!pos || !window.read(capture.next, context_.swapped, pair)) {
      cancel("Frames are no longer in the buffer.");
      return false;
    }

    if (!same_rate(capture.rate, pos->rate) || pos->pts == INT64_MIN || pos->pts < capture.origin) {
      cancel("Video timing changed.");
      return false;
    }

    const auto index = capture.next - capture.first;

    if (capture.regular && !capture.rate.matches(capture.origin, pos->pts, index)) {
      if (capture.unseekable) {
        cancel("Video timestamps jumped.");
        return false;
      }

      capture.regular = false;
    }

    // A regular clock allows a precise half-open cut even when container
    // timestamps are rounded to milliseconds. VFR uses actual media time.
    const auto elapsed = elapsed_seconds(pos->pts, capture.origin);

    if (!capture.regular && elapsed >= duration) {
      client_->finish(false);
      capture.open = false;
      return false;
    }

    pixvqa_ipc::Error error;

    if (!client_->append(pair, error)) {
      poll();

      if (pending_) {
        if (config_.verbose) {
          std::cerr << "PixVQA: " << error.detail << std::endl;
        }

        cancel(failure_message(error.code));
      }

      return false;
    }

    ++capture.next;
    capture.seconds = capture.regular ? capture.rate.seconds(index + 1) : elapsed + std::max<int64_t>(0, pos->duration) / 1000000.0;

    if (covered(*pos, index + 1, capture.regular, duration, capture.origin)) {
      client_->finish(false);
      capture.open = false;
      return false;
    }
  }

  if (eof) {
    client_->finish(true);
    capture.open = false;
    return false;
  }

  if (!client_->has_credit()) {
    progress(Activity::Waiting);
    return true;
  }

  if (!display_.get_play() || display_.get_buffer_play_loop_mode() != Display::Loop::Off) {
    progress(Activity::Paused);
  } else {
    progress();
  }

  return false;
}

void Jobs::poll() {
  if (!client_ || (!pending_ && !preloading_)) {
    return;
  }

  pixvqa_ipc::Result result;

  while (client_->poll(result)) {
    if (result.id) {
      pending_ = false;
      capture_.open = false;

      if (discarded_) {
        discarded_ = false;
        continue;
      }
    } else {
      preloading_ = false;
    }

    if (!result.error.empty()) {
      if (config_.verbose && result.id) {
        std::cerr << "PixVQA #" << result.id << " left-key=" << result.left_key << " right-key=" << result.right_key << " pts-us=" << result.first.pts << " status=failed" << std::endl;
      }

      report_failure(result.error);
    } else if (!result.id) {
      const bool unavailable = std::any_of(result.models.begin(), result.models.end(), [](const auto& entry) { return !entry.second.unavailable.empty(); });

      (unavailable ? std::cerr : std::cout) << preload_message(result, config_.verbose) << std::flush;

      if (!pending_) {
        display_.set_pending_message(unavailable ? "Could not load a model. See console for details." : "PixVQA ready");
      }
    } else {
      if (config_.verbose) {
        std::cout << "PixVQA worker " << result.worker << std::endl;
      }

      std::cout << console_report(result, config_.metrics, config_.verbose) << std::endl;

      display_.set_pending_message(result_message(result, config_.metrics));
    }

    for (const auto& file : result.files) {
      std::cout << "Saved " << file << std::endl;
    }

    if (!result.export_error.empty()) {
      std::cerr << "Could not save metrics: " << result.export_error << std::endl;
    }
  }

  if ((preloading_ && !pending_) || (pending_ && !discarded_ && context_.mode == Mode::Frame)) {
    progress();
  }
}

}  // namespace metrics
