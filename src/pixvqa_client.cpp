#include "pixvqa_client.h"

#include <SDL3/SDL_cpuinfo.h>
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <future>
#include <set>
#include <utility>
extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
}
#include "frame_metadata.h"
#include "metrics_export.h"
#include "pixvqa/fipc.hpp"
#include "pixvqa_process.h"
#include "pixvqa_reply.h"

namespace pixvqa_ipc {
namespace {
using fipc::contains;
using fipc::Record;
using fipc::require;
using std::to_string;
using Clock = Process::Clock;

struct FrameDeleter {
  void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using Frame = std::unique_ptr<AVFrame, FrameDeleter>;

struct OwnedPair {
  Frame left, right;
  Timing timing{};
};

using Source = std::function<bool(OwnedPair&)>;

uint64_t span(const Timing& first, const Timing& last) {
  if (first.pts == AV_NOPTS_VALUE || last.pts == AV_NOPTS_VALUE || last.duration <= 0) {
    return 0;
  }

  const auto elapsed = static_cast<uint64_t>(last.pts) - static_cast<uint64_t>(first.pts);
  require(last.pts >= first.pts && elapsed <= UINT64_MAX - last.duration, "invalid comparison span");

  return elapsed + last.duration;
}

bool valid(const AVFrame* frame, const SDL_Rect& roi) {
  if (!frame || (frame->format != AV_PIX_FMT_RGB24 && frame->format != AV_PIX_FMT_RGB48LE)) {
    return false;
  }

  const int64_t bytes = frame->format == AV_PIX_FMT_RGB24 ? 3 : 6;

  if (!frame->buf[0] || !frame->data[0] || frame->width <= 0 || frame->height <= 0 || frame->linesize[0] < bytes * frame->width || roi.x < 0 || roi.y < 0 || roi.w <= 0 || roi.h <= 0 || roi.x > frame->width - roi.w ||
      roi.y > frame->height - roi.h) {
    return false;
  }

  // The player's pool may align data[0] away from the start of buf[0].
  const auto offset = reinterpret_cast<uintptr_t>(frame->data[0]) - reinterpret_cast<uintptr_t>(frame->buf[0]->data);
  const uint64_t end = uint64_t(roi.y + roi.h - 1) * frame->linesize[0] + uint64_t(roi.x + roi.w) * bytes;

  return offset <= frame->buf[0]->size && end <= frame->buf[0]->size - offset;
}

std::string pts(const AVFrame& frame) {
  return frame.pts == AV_NOPTS_VALUE ? "unknown" : to_string(frame.pts);
}

struct Worker {
  fipc::Catalog catalog;
  std::string description, version, build;
  std::vector<std::string> formats, modes;
  uint64_t max_side, max_pixels, max_bytes, max_frames;
};

Worker discover(Process& pipe, const std::string& path, Clock::time_point deadline) {
  Worker worker{};
  const auto greeting = pipe.line(deadline);

  try {
    const auto hello = fipc::parse(greeting);
    require(hello.op == "READY" && hello.get("minor") == fipc::minor_version, "need " + fipc::protocol());
    hello.check("READY", {"minor", "version", "build", "formats", "modes", "max-side", "max-bytes", "max-pixels", "max-frames"});

    worker.version = hello.get("version");
    worker.build = hello.get("build");
    worker.formats = fipc::list(hello.get("formats"));
    worker.modes = fipc::list(hello.get("modes"));
    worker.max_side = hello.integer("max-side", fipc::max_dimension);
    worker.max_bytes = hello.integer("max-bytes", fipc::max_frame_bytes);
    worker.max_pixels = hello.integer("max-pixels", fipc::max_pixels);
    worker.max_frames = hello.integer("max-frames", fipc::max_frames);

    require(worker.max_side && worker.max_bytes && worker.max_pixels && worker.max_frames, "invalid worker limits");

    pipe.send(fipc::encode("DESCRIBE"), deadline);
    while (worker.catalog.add(fipc::parse(pipe.line(deadline)))) {
    }

    worker.description = path + " " + worker.version + " (" + worker.build + "), " + fipc::protocol() + ", " + to_string(worker.catalog.metrics.size()) + " metrics";
  } catch (const WorkerError&) {
    throw;
  } catch (const std::runtime_error& e) {
    throw WorkerError(ErrorCode::IncompatibleWorker, e.what());
  }

  return worker;
}

// The worker requests independent pixels by side only. All rectangles are
// computed here from the immutable, locally validated comparison geometry.
struct Plan {
  explicit Plan(const Result& result) : id(to_string(result.id)), sequence(result.context.mode != Mode::Frame) {}

  const std::string id;
  const bool sequence;
  bool partial{false}, inference{false};

  fipc::Rect paired, left, right;
  std::string next;

  // A trace leaves this list when its summary arrives.
  std::vector<Score*> pending;

  void request(const Record& reply) {
    next = reply.get("next");

    require(next == "none" || next == "left" || next == "right" || next == "both", "invalid pixel request");
    require((next != "left" && next != "both") || !left.empty(), "unrequested left input");
    require((next != "right" && next != "both") || !right.empty(), "unrequested right input");
  }
};

bool matches(const Record& reply, const Score& score) {
  return reply.get("metric") == score.metric.name && reply.get("side") == score.side;
}

class Session {
 public:
  Session(const metrics::Options& options, const Timeouts& timeouts, const Process::Deadline& interrupt_at, std::atomic<Stage>& stage) : options_(options), timeouts_(timeouts), pipe_(interrupt_at), stage_(stage) {}

  void connect(Result& result) {
    if (pipe_.cancelling()) {
      return;
    }

    if (!pipe_.running()) {
      const auto path = pipe_.open(options_.executable, options_.worker_diagnostics);
      worker_ = discover(pipe_, path, Clock::now() + timeouts_.startup);

      try {
        options_.validate(worker_.catalog);
      } catch (const std::logic_error& e) {
        throw WorkerError(ErrorCode::Selection, e.what());
      }
    }

    result.worker = worker_.description;
    result.protocol = fipc::protocol();
    result.version = worker_.version;
    result.build = worker_.build;
  }

  void preload(Result& result, const PreloadInputs& inputs) {
    const auto selected = options_.expand(worker_.catalog, inputs.left.hdr() || inputs.right.hdr(), true);

    for (const auto& name : selected) {
      const auto& metric = worker_.catalog.metrics.at(name);

      if (!metric.preload()) {
        continue;
      }

      if (metric.independent()) {
        const auto eligible = [&](const fipc::Picture& p) { return !p.rgb_depth || (!p.nr.empty() && metric.has(p.hdr() ? "hdr" : "sdr")); };
        const bool left = options_.nr_sides != metrics::Sides::Right && eligible(inputs.left);
        const bool right = options_.nr_sides != metrics::Sides::Left && eligible(inputs.right);

        if (!left && !right) {
          continue;
        }
      }

      if (pipe_.cancelling()) {
        return;
      }

      stage_ = Stage::Loading;

      const std::vector<fipc::Field> fields{
          {"id", "0"},
          {"metric", name},
          {"device", metric.model == "cpu" ? "cpu" : options_.device},
          {"threads", to_string(options_.threads)},
          {"nr-sides", metric.independent() ? options_.nr_sides_name() : "none"},
      };

      pipe_.send(fipc::encode("PRELOAD", fields), Clock::now() + timeouts_.transfer);

      const auto reply = read("0", Clock::now() + timeouts_.load);

      if (reply.op == "SKIP") {
        reply.check("SKIP", {"id", "metric", "reason"});
        require(reply.get("metric") == name && reply.get("reason") != "none", "invalid preload failure");

        auto& model = result.models[name];
        model.label = metric.label;
        model.unavailable = reply.get("reason");
      } else {
        result.models.emplace(name, response::model(reply, metric, options_.device));
      }
    }
  }

  void score(Result& result, OwnedPair pair, uint64_t count, const Source& next, std::atomic<size_t>& processed) {
    Plan plan(result);

    if (pipe_.cancelling() || !begin(result, *pair.left, count, plan)) {
      return;
    }

    stage_ = Stage::Scoring;

    // CANCEL is legal after ACCEPT or an ACK, never inside a pixel block.
    for (uint64_t index = 0; !pipe_.cancelling(); ++index) {
      if (index >= worker_.max_frames) {
        throw WorkerError(ErrorCode::FrameLimit, "FIPC/3: worker frame limit reached");
      }

      exchange(index, count, pair, plan, result);
      result.timeline.push_back(pair.timing);
      pair = {};  // Release both retained buffers before waiting for more input.
      processed = index + 1;

      if (index + 1 == count || !next(pair)) {
        break;
      }
    }

    const bool cancel = pipe_.cancelling();
    const auto& id = plan.id;
    const auto frames = to_string(result.timeline.size());

    if (!result.timeline.empty()) {
      result.span_us = span(result.timeline.front(), result.timeline.back());
    }

    stage_ = Stage::Finishing;

    const auto finish = Clock::now() + timeouts_.transfer;

    if (cancel) {
      pipe_.send(fipc::encode("CANCEL", {{"id", id}}), finish);
    } else {
      pipe_.send(fipc::encode("END", {{"id", id}, {"count", frames}}), finish);

      // Deferred scores may be interleaved by metric or side. A trace
      // must be complete before its summary can close it.
      if (plan.sequence) {
        while (!plan.pending.empty()) {
          receive(read(id, Clock::now() + timeouts_.inference), result.timeline.size(), true, plan, result);
        }
      } else {
        for (const auto* score : plan.pending) {
          if (score->metric.delivery == "deferred") {
            receive(read(id, Clock::now() + timeouts_.inference), 1, true, plan, result);
          }
        }
      }
    }

    const auto duration = result.timeline.empty() ? "0" : result.span_us ? to_string(result.span_us) : "unknown";
    done(read(id, Clock::now() + timeouts_.transfer), frames, duration, cancel ? "cancelled" : plan.partial ? "partial" : "ok");
  }

  void invalidate() { pipe_.close(false); }

 private:
  bool begin(Result& result, const AVFrame& left, uint64_t count, Plan& plan) {
    const auto& ctx = result.context;
    const auto& a = result.left;
    const auto& b = result.right;

    const bool wide = left.format == AV_PIX_FMT_RGB48LE;
    const auto format = wide ? "rgb48le" : "rgb24";
    const auto mode = !plan.sequence ? "frame" : ctx.mode == Mode::Buffer ? "buffer" : "capture";
    const fipc::Rect roi{ctx.region.x, ctx.region.y, ctx.region.w, ctx.region.h};

    if (!contains(worker_.modes, mode) || !contains(worker_.formats, format)) {
      throw WorkerError(ErrorCode::IncompatibleWorker, "PixVQA does not support this mode or pixel format");
    }

    if (count > worker_.max_frames) {
      throw WorkerError(ErrorCode::FrameLimit, "FIPC/3: buffer exceeds worker frame limit");
    }

    result.selected = options_.expand(worker_.catalog, a.hdr() || b.hdr(), plan.sequence);

    if (result.selected.empty()) {
      throw WorkerError(ErrorCode::Selection, "Use Ctrl+M for the buffer or Alt+M for a timed capture");
    }

    bool independent = false;

    for (const auto& name : result.selected) {
      const auto& metric = worker_.catalog.metrics.at(name);
      const auto range = options_.ranges.find(name);

      const auto add = [&](const std::string& side) {
        result.scores.emplace_back();
        auto& score = result.scores.back();

        score.metric = metric;
        score.side = side;
        score.bounds = range == options_.ranges.end() ? metric.qcs : range->second;
      };

      if (metric.independent()) {
        independent = true;

        if (options_.nr_sides != metrics::Sides::Right) {
          add("left");
        }

        if (options_.nr_sides != metrics::Sides::Left) {
          add("right");
        }
      } else {
        add("pair");
      }

      plan.inference |= metric.preload();
      result.qcs_enabled |= plan.sequence && options_.qcs && metric.supports_qcs();
    }

    const auto rendition = "right-" + to_string(ctx.right_index + 1);

    std::vector<fipc::Field> fields{
        {"id", plan.id},
        {"mode", mode},
        {"count", to_string(count)},
        {"metrics", fipc::join(result.selected)},
        {"device", options_.device},
        {"threads", to_string(options_.threads)},

        {"width", to_string(roi.w)},
        {"height", to_string(roi.h)},
        {"format", format},

        {"left", ctx.swapped ? rendition : "left"},
        {"right", ctx.swapped ? "left" : rendition},
        {"left-trc", a.transfer},
        {"right-trc", b.transfer},
        {"reference", "left"},

        {"timebase", "1:1000000"},
        {"fps-num", to_string(ctx.rate.num)},
        {"fps-den", to_string(ctx.rate.den)},
        {"fps-confidence", ctx.rate.num ? "estimated" : "unknown"},

        {"canvas", to_string(left.width) + ":" + to_string(left.height)},
        {"roi", roi.str()},
        {"left-active", a.active.str()},
        {"right-active", b.active.str()},
        {"left-nr", a.nr.str()},
        {"right-nr", b.nr.str()},
        {"left-color", a.color()},
        {"right-color", b.color()},
        {"left-levels", a.levels()},
        {"right-levels", b.levels()},
        {"nr-sides", independent ? options_.nr_sides_name() : "none"},
    };

    for (const auto& entry : worker_.catalog.options) {
      if (!contains(result.selected, entry.second.metric)) {
        continue;
      }

      const auto setting = options_.settings.find(entry.first);
      result.settings[entry.first] = setting == options_.settings.end() ? entry.second.initial : setting->second;

      if (setting != options_.settings.end()) {
        fields.emplace_back("opt-" + entry.first, setting->second);
      }
    }

    if (plan.sequence) {
      std::vector<std::string> ranges;

      for (const auto& range : options_.ranges) {
        if (contains(result.selected, range.first)) {
          ranges.push_back(range.first + ":" + fipc::decimal(range.second.first) + ":" + fipc::decimal(range.second.second));
        }
      }

      if (!ranges.empty()) {
        result.qcs_ranges = fipc::join(ranges);
      }

      fields.insert(
          fields.end(),
          {
              {"qcs", result.qcs_enabled ? "on" : "off"},
              {"ranges", ranges.empty() ? "none" : result.qcs_ranges},
              {"tick-us", to_string(ctx.rate.tick_us)},
              {"left-height", to_string(result.left_source.height)},
              {"right-height", to_string(result.right_source.height)},
          });
    }

    pipe_.send(fipc::encode("BEGIN", fields), Clock::now() + timeouts_.transfer);

    if (plan.inference) {
      stage_ = Stage::Loading;
    }

    return negotiate(result, plan, wide, count);
  }

  void exchange(uint64_t index, uint64_t count, const OwnedPair& pair, Plan& plan, Result& result) {
    const auto& id = plan.id;
    const auto& left = *pair.left;
    const auto& right = *pair.right;
    const auto& t = pair.timing;
    const bool wide = left.format == AV_PIX_FMT_RGB48LE;
    const auto lrect = plan.next == "both" || plan.next == "left" ? plan.left : plan.paired;
    const auto rrect = plan.next == "both" || plan.next == "right" ? plan.right : plan.paired;

    pipe_.send(
        fipc::encode(
            "FRAME",
            {
                {"id", id},
                {"index", to_string(index)},
                {"pts", t.pts == AV_NOPTS_VALUE ? "unknown" : to_string(t.pts)},
                {"duration", to_string(std::max<int64_t>(0, t.duration))},
                {"left-pts", pts(left)},
                {"right-pts", pts(right)},
                {"left-key", FrameMetadata::make_frame_key(&left)},
                {"right-key", FrameMetadata::make_frame_key(&right)},
                {"left-bytes", to_string(lrect.pixels() * (wide ? 6 : 3))},
                {"right-bytes", to_string(rrect.pixels() * (wide ? 6 : 3))},
            }),
        Clock::now() + timeouts_.transfer);

    send_picture(left, lrect);
    send_picture(right, rrect);

    const auto deadline = Clock::now() + (plan.inference ? timeouts_.inference : timeouts_.scoring);

    for (;;) {
      const auto reply = read(id, deadline);

      if (reply.op == "ACK") {
        reply.check("ACK", {"id", "index", "next"});
        require(reply.integer("index") == index, "wrong acknowledgement");

        plan.request(reply);
        require(index + 1 != count || plan.next == "none", "request past final frame");
        break;
      }

      receive(reply, index + 1, false, plan, result);
    }

    for (const auto* score : plan.pending) {
      if (score->metric.delivery == "live") {
        require(score->received() == (index + 1) / score->sampling.step, "missing live score");
      }
    }
  }

  void receive(const Record& reply, uint64_t frames, bool finishing, Plan& plan, Result& result) const {
    const auto it = std::find_if(plan.pending.begin(), plan.pending.end(), [&](const Score* score) { return matches(reply, *score); });
    require(it != plan.pending.end(), "unexpected metric or side");

    auto& score = **it;

    if (reply.op == "SUMMARY") {
      require(finishing && plan.sequence, "unexpected summary");
      response::summary(reply, score, result, options_);

      plan.partial |= !score.unavailable.empty();
      plan.pending.erase(it);
      return;
    }

    const auto& s = score.sampling;

    require(score.metric.delivery == (finishing ? "deferred" : "live"), "unexpected result phase");
    require(score.received() < frames / s.step && reply.integer("index") == score.received() * s.step + s.offset, "unexpected sample index");

    response::sample(reply, score, result, options_.export_format != metrics::Export::Off);
    plan.partial |= reply.op == "ERROR";
  }

  bool negotiate(Result& result, Plan& plan, bool wide, uint64_t count) {
    const auto deadline = Clock::now() + (plan.inference ? timeouts_.load : timeouts_.scoring);
    Record reply;

    for (;;) {
      reply = read(plan.id, deadline);

      if (reply.op == "ACCEPT" || reply.op == "DONE") {
        break;
      }

      if (reply.op == "MODEL") {
        const auto& name = reply.get("metric");
        require(contains(result.selected, name) && !result.models.count(name), "unexpected model");

        result.models.emplace(name, response::model(reply, worker_.catalog.metrics.at(name), options_.device));
        continue;
      }

      const auto it = std::find_if(result.scores.begin(), result.scores.end(), [&](const Score& score) { return matches(reply, score); });
      require(it != result.scores.end(), "unsolicited metric plan");

      response::plan(reply, *it, count, result);
      plan.partial |= reply.op == "SKIP";
    }

    bool left = false, right = false;
    std::set<std::string> models;

    for (auto& score : result.scores) {
      if (!score.unavailable.empty()) {
        continue;
      }

      require(score.sampling.step, "missing metric plan");

      if (score.metric.model != "none") {
        require(result.models.count(score.metric.name), "missing model");
        models.insert(score.metric.name);
      }

      // Results are in selection order, with the two sides next to one
      // another. Both must describe the same series in the export.
      if (!plan.pending.empty() && plan.pending.back()->metric.name == score.metric.name) {
        require(plan.pending.back()->sampling == score.sampling, "inconsistent sampling across sides");
      }

      if (score.paired()) {
        const auto& roi = result.context.region;
        plan.paired = {roi.x, roi.y, roi.w, roi.h};
        require(!plan.paired.empty(), "missing paired crop");
      }

      left |= score.side == "left";
      right |= score.side == "right";
      plan.pending.push_back(&score);
    }

    require(models.size() == result.models.size(), "model for skipped metric");

    if (plan.pending.empty()) {
      done(reply, "0", "0", "unavailable");
      return false;
    }

    const auto region = [&](const fipc::Picture& picture, bool independent) {
      auto rect = plan.paired;

      if (independent) {
        require(!picture.nr.empty(), "missing independent crop");
        rect = rect.joined(picture.nr);
      }

      if (!rect.empty()) {
        require(picture.active.contains(rect) && picture.unsupported(wide ? 16 : 8).empty(), "invalid picture");
        require(rect.fits() && uint64_t(std::max(rect.w, rect.h)) <= worker_.max_side && rect.pixels() <= worker_.max_pixels && rect.pixels() * (wide ? 6 : 3) <= worker_.max_bytes, "invalid payload size");
      }

      return independent ? rect : fipc::Rect{};
    };

    plan.left = region(result.left, left);
    plan.right = region(result.right, right);

    reply.check("ACCEPT", {"id", "next"});
    plan.request(reply);
    return true;
  }

  Record read(const std::string& id, Clock::time_point deadline) {
    auto reply = fipc::parse(pipe_.line(deadline));
    require(reply.get("id") == id, "wrong job id");

    return reply;
  }

  static void done(const Record& reply, const std::string& count, const std::string& span, const std::string& status) {
    reply.check("DONE", {"id", "count", "span-us", "status"});
    require(reply.get("count") == count && reply.get("span-us") == span && reply.get("status") == status, "unexpected final status");
  }

  void send_picture(const AVFrame& frame, fipc::Rect roi) {
    if (roi.empty()) {
      return;
    }

    const size_t bytes = frame.format == AV_PIX_FMT_RGB24 ? 3 : 6;
    const size_t row = static_cast<size_t>(roi.w) * bytes;
    const size_t pitch = frame.linesize[0];

    const auto* start = frame.data[0] + static_cast<size_t>(roi.y) * pitch + static_cast<size_t>(roi.x) * bytes;

    if (pitch == row) {
      pipe_.write(start, row * roi.h, timeouts_.transfer);
    } else {
      for (int y = 0; y < roi.h; ++y) {
        pipe_.write(start + y * pitch, row, timeouts_.transfer);
      }
    }
  }

  const metrics::Options& options_;
  const Timeouts& timeouts_;
  Process pipe_;
  std::atomic<Stage>& stage_;
  Worker worker_{};
};

}  // namespace

std::string metric_help(const std::string& executable) {
  // Process owns the pipe signal mask on its private thread.
  return std::async(
             std::launch::async,
             [&] {
               Process::Deadline deadline{Clock::time_point::max()};
               Process pipe(deadline);

               try {
                 const auto path = pipe.open(executable, false);
                 const auto worker = discover(pipe, path, Clock::now() + Timeouts{}.startup);

                 return metrics::help(&worker.catalog);
               } catch (const WorkerError& error) {
                 if (error.code == ErrorCode::NotFound && executable.empty()) {
                   return metrics::help();
                 }

                 throw;
               }
             })
      .get();
}

struct Client::Job {
  std::unique_ptr<Result> result{std::make_unique<Result>()};
  std::deque<OwnedPair> pending;
  uint64_t count{0}, remaining_bytes{0};
  int width{0}, height{0};

  // Original dimensions and sampling can change even on a constant
  // stretch canvas. Freeze the inputs before conversion, too.
  using Geometry = std::array<int, 6>;
  Geometry left_geometry{}, right_geometry{};

  static Geometry geometry(const AVFrame* frame) {
    return {
        {FrameMetadata::get_original_width(frame, frame->width),
         FrameMetadata::get_original_height(frame, frame->height),
         frame->sample_aspect_ratio.num,
         frame->sample_aspect_ratio.den,
         FrameMetadata::source_format(frame),
         FrameMetadata::conversion_flags(frame)}};
  }

  Timing first{}, last{};
  bool closed{false}, short_eof{false};

  bool retain(const PairView& view, const metrics::Options& options, Error& error);
};

bool Client::Job::retain(const PairView& view, const metrics::Options& options, Error& error) {
  const auto& context = result->context;
  const auto& roi = context.region;

  error = {};

  const auto* left = view.left;
  const auto* right = view.right;

  const bool empty = !roi.x && !roi.y && !roi.w && !roi.h;

  // Check the whole canvas before the worker chooses a subset of either side.
  if (!left || !right || left->format != right->format || left->width != right->width || left->height != right->height || !valid(left, {0, 0, left->width, left->height}) || !valid(right, {0, 0, right->width, right->height}) ||
      (!empty && (!valid(left, roi) || !valid(right, roi)))) {
    error = {ErrorCode::Other, "requires matching reference-counted RGB24 or RGB48LE frames and a valid region"};
    return false;
  }

  if (std::max(roi.w, roi.h) > static_cast<int>(fipc::max_dimension) || static_cast<uint64_t>(roi.w) * roi.h > fipc::max_pixels) {
    error = {ErrorCode::PictureTooLarge, "comparison region is too large for PixVQA"};
    return false;
  }

  const bool visible = options.roi == metrics::Region::Visible;

  const auto a = describe_picture(*left, context.fit, context.left_settings, visible ? &context.left_visible : nullptr);
  const auto b = describe_picture(*right, context.fit, context.right_settings, visible ? &context.right_visible : nullptr);

  const fipc::Rect crop{roi.x, roi.y, roi.w, roi.h};

  for (const auto* side : {&a, &b}) {
    if (!empty && !side->active.contains(crop)) {
      error = {ErrorCode::Other, "region includes canvas padding"};
      return false;
    }
  }

  const Timing t{view.pts, std::max<int64_t>(0, view.duration), view.shift, left->pts, right->pts, FrameMetadata::get_filter_generation(left), FrameMetadata::get_filter_generation(right)};

  if (count >= max_sequence_pairs) {
    error = {ErrorCode::FrameLimit, "too many pairs. Reduce duration or buffer length"};
    return false;
  }

  if (!count) {
    left_geometry = geometry(left);
    right_geometry = geometry(right);
    width = left->width;
    height = left->height;
    first = t;

    result->first = t;
    result->canvas = {width, height};
    result->left_source = {left_geometry[0], left_geometry[1]};
    result->right_source = {right_geometry[0], right_geometry[1]};
    result->left = a;
    result->right = b;
    result->left_key = FrameMetadata::make_frame_key(left);
    result->right_key = FrameMetadata::make_frame_key(right);
  } else {
    auto same = [](const fipc::Picture& p, const fipc::Picture& q) { return p.active.str() == q.active.str() && p.nr.str() == q.nr.str() && p.transfer == q.transfer && p.color() == q.color(); };

    if (left->width != width || left->height != height || !same(a, result->left) || !same(b, result->right) || left_geometry != geometry(left) || right_geometry != geometry(right) || t.left_generation != first.left_generation ||
        t.right_generation != first.right_generation || (t.pts != AV_NOPTS_VALUE && last.pts != AV_NOPTS_VALUE && t.pts < last.pts)) {
      error = {ErrorCode::ComparisonChanged, "comparison changed during the sequence"};
      return false;
    }
  }

  if (context.mode != Mode::Frame) {
    // Limit live retained bytes too, even if a small visible ROI is cut
    // out of a much larger canvas. One pair in flight plus two queued.
    if (context.mode == Mode::Capture) {
      remaining_bytes = uint64_t{512} << 20;
    }

    for (const auto* frame : {left, right}) {
      if (frame->buf[0]->size > remaining_bytes) {
        error = context.mode == Mode::Capture ? Error{ErrorCode::PictureTooLarge, "capture pair exceeds 512 MiB. Reduce the comparison dimensions"}
                                              : Error{ErrorCode::SnapshotTooLarge, "snapshot exceeds memory limit. Use Alt+M to stream or reduce --frame-buffer-size"};
        return false;
      }

      remaining_bytes -= frame->buf[0]->size;
    }
  }

  OwnedPair pair{Frame(av_frame_clone(left)), Frame(av_frame_clone(right)), t};

  if (!pair.left || !pair.right) {
    error = {ErrorCode::Other, "could not retain frames"};
    return false;
  }

  pending.push_back(std::move(pair));
  last = t;
  ++count;

  return true;
}

Client::Client(metrics::Options options, Timeouts timeouts, PreloadInputs inputs)
    : options_(std::move(options)), timeouts_(timeouts), thread_([this, inputs = std::move(inputs)] {
        run(inputs);

        // std::thread has no SDL thread trampoline to release the error buffer.
        SDL_CleanupTLS();
      }) {}

Client::~Client() {
  {
    std::lock_guard<std::mutex> lock(mutex_);

    stop_ = true;
    cancelled_ = true;
    interrupt_at_ = Clock::time_point::min();
  }

  wake_.notify_one();
  thread_.join();
}

const char* Result::status() const {
  if (!error.empty()) {
    return "failed";
  }

  bool usable = false, partial = short_eof;

  for (const auto& score : scores) {
    usable |= score.unavailable.empty() || !score.samples.empty();
    partial |=
        !score.unavailable.empty() || score.excluded != 0 || (!score.qcs_unavailable.empty() && score.qcs_unavailable != "disabled" && !(score.sampling.window && score.qcs_unavailable == "need-two-samples" && score.samples.size() == 1));
  }

  return !usable ? "unavailable" : partial ? "partial" : "complete";
}

bool Client::cancel() {
  std::lock_guard<std::mutex> lock(mutex_);

  // Once a report has been sealed, poll the result. A late keypress must
  // never announce cancellation after we have published a file.
  if (!busy_ || completed_ || cancelled_ || stage_ == Stage::Publishing) {
    return false;
  }

  // Stop feeding frames immediately. Give the worker one bounded interval
  // to finish the outstanding exchange, including a possible END response.
  interrupt_at_ = Clock::now() + timeouts_.cancel;
  cancelled_ = true;

  wake_.notify_one();
  return true;
}

bool Client::submit(const AVFrame* left, const AVFrame* right, FrameContext context, Error& error) {
  const auto* clock = context.swapped ? right : left;

  return submit({left, right, clock ? clock->pts : AV_NOPTS_VALUE, context.duration_us, 0}, context, error);
}

bool Client::submit(const PairView& pair, FrameContext context, Error& error) {
  context.mode = Mode::Frame;
  return start({pair}, context, error);
}

bool Client::sequence(const std::vector<PairView>& pairs, FrameContext context, Error& error) {
  if (pairs.empty() || context.mode == Mode::Frame || (context.mode == Mode::Capture && pairs.size() != 1)) {
    error = {ErrorCode::Other, "expected a synchronized buffer or one capture start pair"};
    return false;
  }

  return start(pairs, context, error);
}

bool Client::start(const std::vector<PairView>& pairs, FrameContext context, Error& error) {
  std::lock_guard<std::mutex> lock(mutex_);

  if (busy_) {
    error = {ErrorCode::Other, "previous request is still pending"};
    return false;
  }

  auto next = std::make_unique<Job>();
  next->result->context = context;
  next->closed = context.mode != Mode::Capture;

  if (context.mode == Mode::Buffer) {
    const auto ram = SDL_GetSystemRAM();
    next->remaining_bytes = uint64_t(ram > 0 ? std::min(ram / 4, 8192) : 2048) << 20;
  }

  for (const auto& pair : pairs) {
    if (!next->retain(pair, options_, error)) {
      return false;
    }
  }

  next->result->id = next_id_++;
  interrupt_at_ = Clock::time_point::max();
  cancelled_ = false;
  processed_ = 0;
  job_ = std::move(next);
  busy_ = true;

  wake_.notify_one();
  return true;
}

bool Client::has_credit() {
  std::lock_guard<std::mutex> lock(mutex_);

  return job_ && !cancelled_ && !job_->closed && job_->pending.size() < 2;
}

bool Client::append(const PairView& pair, Error& error) {
  std::lock_guard<std::mutex> lock(mutex_);

  if (!job_ || job_->closed || cancelled_ || job_->pending.size() >= 2) {
    error = {ErrorCode::Other, "capture cannot accept a pair"};
    return false;
  }

  if (!job_->retain(pair, options_, error)) {
    return false;
  }

  wake_.notify_one();
  return true;
}

void Client::finish(bool short_eof) {
  std::lock_guard<std::mutex> lock(mutex_);

  if (job_ && !job_->closed) {
    job_->closed = true;
    job_->short_eof = short_eof;

    wake_.notify_one();
  }
}

bool Client::poll(Result& result) {
  std::lock_guard<std::mutex> lock(mutex_);

  if (preload_) {
    result = std::move(*preload_);
    preload_.reset();
    return true;
  }

  if (!completed_) {
    return false;
  }

  result = std::move(*completed_);
  completed_.reset();

  busy_ = false;
  return true;
}

void Client::run(const PreloadInputs& inputs) {
  Session session(options_, timeouts_, interrupt_at_, stage_);
  bool preloading = options_.preload;

  for (;;) {
    Job* job = nullptr;
    OwnedPair first;
    uint64_t count = 0;

    if (!preloading) {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [&] { return stop_ || job_; });

      if (stop_) {
        return;
      }

      job = job_.get();
      first = std::move(job->pending.front());

      job->pending.pop_front();

      if (job->result->context.mode != Mode::Capture) {
        count = job->count;
      }
    }

    const auto next = [&](OwnedPair& pair) {
      std::unique_lock<std::mutex> lock(mutex_);

      wake_.wait(lock, [&] { return stop_ || cancelled_ || job->closed || !job->pending.empty(); });

      if (stop_ || cancelled_ || job->pending.empty()) {
        return false;
      }

      pair = std::move(job->pending.front());
      job->pending.pop_front();

      return true;
    };

    auto preload = preloading ? std::make_unique<Result>() : nullptr;
    auto& result = preloading ? *preload : *job->result;

    try {
      stage_ = Stage::Connecting;
      session.connect(result);

      if (preloading) {
        session.preload(result, inputs);
      } else {
        session.score(result, std::move(first), count, next, processed_);

        if (!cancelled_ && result.context.mode != Mode::Capture && result.timeline.empty()) {
          // A short or unsupported snapshot can be rejected before ACCEPT.
          result.timeline.push_back(job->first);

          for (const auto& pair : job->pending) {
            result.timeline.push_back(pair.timing);
          }

          result.span_us = span(job->first, job->last);
        }
      }
    } catch (const WorkerError& e) {
      result.error = {e.code, e.what()};
    } catch (const std::exception& e) {
      result.error = {ErrorCode::Other, e.what()};
    }

    if (!result.error.empty()) {
      result.scores.clear();
      result.models.clear();
      session.invalidate();
    }

    // Release retained pictures before exporting. All writes stay off
    // the playback thread, including a potentially long sample trace.
    std::unique_ptr<Job> retired;

    {
      std::lock_guard<std::mutex> lock(mutex_);

      if (stop_) {
        return;
      }

      if (preloading) {
        preload_ = std::move(preload);
        preloading = false;
        stage_ = Stage::Idle;
        continue;
      }

      result.short_eof = job->short_eof;
      result.submitted = job->count;
      result.processed = processed_;

      retired = std::move(job_);
    }

    retired->pending.clear();
    first = {};

    if (options_.export_format != metrics::Export::Off && !cancelled_) {
      stage_ = Stage::Exporting;

      const auto seal = [&] {
        std::lock_guard<std::mutex> lock(mutex_);

        if (stop_ || cancelled_) {
          return false;
        }

        stage_ = Stage::Publishing;
        return true;
      };

      try {
        metrics::write_export(result, options_, cancelled_, seal);
      } catch (const std::exception& e) {
        result.export_error = e.what();  // A disk failure must preserve the scores.
      }
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (stop_) {
      return;
    }

    if (cancelled_) {
      result.scores.clear();
      result.error = {ErrorCode::Cancelled, "cancelled"};
    }

    completed_ = std::move(retired->result);
    stage_ = Stage::Idle;
  }
}

}  // namespace pixvqa_ipc
