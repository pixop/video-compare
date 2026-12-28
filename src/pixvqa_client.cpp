#include "pixvqa_client.h"

#include <SDL3/SDL_cpuinfo.h>
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <map>
#include <utility>
extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
}
#include "frame_metadata.h"
#include "metrics_export.h"
#include "pixvqa/fipc.hpp"
#include "pixvqa/metric_inputs.hpp"
#include "pixvqa_process.h"
#include "pixvqa_reply.h"

namespace pixvqa_ipc {
namespace {
using fipc::MetricContract;
using fipc::Record;
using fipc::require;
using std::to_string;
using Clock = Process::Clock;
const std::string cvqa = "cvqa-hdr-nr";
const std::string simple = "simplevqa";
const std::string cambi = "cambi";
const std::string cvvdp = "cvvdp";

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

bool contains(const std::vector<std::string>& values, const std::string& value) {
  return std::find(values.begin(), values.end(), value) != values.end();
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

void require_capability(bool available, const char* message) {
  if (!available) {
    throw WorkerError(ErrorCode::IncompatibleWorker, std::string("FIPC/3: ") + message);
  }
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
      const auto greeting = pipe_.line(Clock::now() + timeouts_.startup);

      try {
        read_capabilities(path, greeting);
      } catch (const std::runtime_error& e) {
        throw WorkerError(ErrorCode::IncompatibleWorker, e.what());
      }
    }

    result.worker = worker_;
    result.protocol = protocol_;
    result.version = version_;
    result.build = build_;
  }

  void preload(Result& result, const PreloadInputs& inputs) {
    const auto selected = options_.expand(inputs.left.hdr() || inputs.right.hdr(), true);

    for (const auto& contract : fipc::metric_contracts()) {
      const auto& preload = contract.preload;
      const std::string metric = contract.name;

      if (!preload.minor || minor_ < preload.minor || !contains(selected, metric) || !contains(advertised_, metric)) {
        continue;
      }

      if (preload.capability && !contains(modes_, preload.capability)) {
        continue;
      }

      if (contract.independent()) {
        const auto eligible = [&](const fipc::Picture& p) { return !p.rgb_depth || (fipc::nr_error(p, p.rgb_depth, {}).empty() && contract.side_error(p).empty()); };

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

      std::vector<fipc::Field> fields{
          {"id", "0"},
          {"metric", metric},
          {"device", preload.device ? preload.device : options_.device},
          {"threads", to_string(options_.threads)},
      };

      if (preload.per_side) {
        fields.emplace_back("nr-sides", options_.nr_sides_name());
      }

      pipe_.send(fipc::encode("PRELOAD", fields), Clock::now() + timeouts_.transfer);

      const auto reply = read("0", Clock::now() + timeouts_.load);

      if (reply.op == "SKIP") {
        reply.check("SKIP", {"id", "metric", "reason"});
        require(reply.get("metric") == metric && reply.get("reason") != "none", "invalid preload failure");

        result.models[metric].unavailable = reply.get("reason");
      } else {
        loaded(reply, result, metric);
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
      if (index >= max_frames_) {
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

      for (const auto& metric : plan.native) {
        if (fipc::deferred(metric)) {
          read_trace(metric, {}, 1, plan, result);
        }
      }

      if (plan.sequence) {
        for (auto& score : result.scores) {
          if (!score.unavailable.empty()) {
            continue;  // Skipped before ACCEPT.
          }

          if (score.windows) {
            score.spatial_samples = read_trace(score.name, score.side, result.simple.step, plan, result);
          }

          const auto reply = read(id, Clock::now() + timeouts_.inference);
          response::summary(reply, score, result, plan.schedule, options_);

          if (!score.unavailable.empty()) {
            plan.partial = true;
          }
        }
      }
    }

    const auto duration = result.timeline.empty() ? "0" : result.span_us ? to_string(result.span_us) : "unknown";
    done(read(id, Clock::now() + timeouts_.transfer), frames, duration, cancel ? "cancelled" : plan.partial ? "partial" : "ok");
  }

  void invalidate() { pipe_.close(false); }

 private:
  void read_capabilities(const std::string& path, const std::string& greeting) {
    const auto hello = fipc::parse(greeting);
    const std::initializer_list<const char*> extra = {"max-pixels", "alignment48", "min48-psnr", "min48-ssim", "min48-msssim"};

    minor_ = hello.integer("minor");

    require(minor_ <= 4, "unsupported worker version, expected FIPC/3.0 through 3.4");

    extended_ = minor_ >= 1;
    sequences_ = minor_ >= 3;
    deferred_ = minor_ >= 4;

    hello.check(
        "READY",
        {"minor", "version", "build", "formats", "modes", "max-side", "max-bytes", "max-frames", "devices", "metrics", "models", "loaded", "qcs", "transfer", "alignment", "min-psnr", "min-ssim", "min-msssim"},
        extended_ ? extra : std::initializer_list<const char*>{});

    const auto formats = fipc::list(hello.get("formats"));
    transfers_ = fipc::list(hello.get("transfer"));

    require(contains(formats, "rgb24") && contains(fipc::list(hello.get("modes")), "frame") && contains(transfers_, "sdr") && contains(fipc::list(hello.get("devices")), "cpu"), "worker lacks the SDR frame profile");

    max_side_ = hello.integer("max-side");
    max_bytes_ = hello.integer("max-bytes");
    max_pixels_ = extended_ ? hello.integer("max-pixels") : max_bytes_ / 3;
    require(max_side_ && max_bytes_ && max_pixels_ && hello.integer("max-frames") && hello.integer("alignment") == 2, "invalid worker limits");

    if (extended_) {
      require(contains(formats, "rgb48le") && hello.integer("alignment48") == 1, "invalid RGB48 profile");
    }

    advertised_ = fipc::list(hello.get("metrics"));
    modes_ = fipc::list(hello.get("modes"));
    qcs_ = sequences_ ? fipc::list(hello.get("qcs")) : std::vector<std::string>{};
    max_frames_ = hello.integer("max-frames");

    for (const auto* name : {"psnr", "ssim", "msssim"}) {
      const auto min = hello.integer(std::string("min-") + name, max_side_);
      require(min > 0, "invalid minimum dimensions");

      min_side_[name] = min;

      if (extended_) {
        const auto min48 = hello.integer(std::string("min48-") + name, max_side_);
        require(min48 > 0, "invalid RGB48 minimum dimensions");

        min_side48_[name] = min48;
      }
    }

    protocol_ = "FIPC/3." + to_string(minor_);
    version_ = hello.get("version");
    build_ = hello.get("build");
    worker_ =
        path + " " + hello.get("version") + " (" + hello.get("build") + "), formats=" + hello.get("formats") + ", metrics=" + hello.get("metrics") + ", native-devices=" + hello.get("devices") + ", configured-models=" + hello.get("models");
  }

  struct Plan {
    explicit Plan(const Result& result) : id(to_string(result.id)), sequence(result.context.mode != Mode::Frame) {
      const auto& r = result.context.region;
      roi = {r.x, r.y, r.w, r.h};
    }

    const std::string id;
    const bool sequence;
    fipc::Rect roi, left, right;

    bool partial{false}, deferred{false}, trace_simple{false};
    bool loads_model{false}, inference{false};

    fipc::Schedule schedule;
    std::vector<std::string> native;

    struct SideMetric {
      const MetricContract* metric;
      std::vector<std::string> sides;
    };

    std::vector<SideMetric> independent;

    SideMetric* request(const std::string& name) {
      for (auto& entry : independent) {
        if (entry.metric->name == name) {
          return &entry;
        }
      }

      return nullptr;
    }

    bool active(const std::string& name) {
      const auto* entry = request(name);
      return entry && !entry->sides.empty();
    }

    // Built once at ACCEPT. A side can have both frame and midpoint scores.
    struct Expected {
      std::string name, side;
      bool sampled{false}, pending{false};
    };

    std::vector<Expected> immediate;
    bool every_left{false}, every_right{false};

    static std::string side_list(const std::vector<std::string>& sides) { return sides.empty() ? "none" : sides.size() == 2 ? "both" : sides.front(); }
  };

  bool begin(Result& result, const AVFrame& left, uint64_t count, Plan& plan) {
    const auto& ctx = result.context;
    const auto& a = result.left;
    const auto& b = result.right;

    const bool wide = left.format == AV_PIX_FMT_RGB48LE;
    const auto roi = plan.roi;

    const bool sequence = plan.sequence;
    const auto mode = !sequence ? "frame" : ctx.mode == Mode::Buffer ? "buffer" : "capture";

    require_capability(!sequence || (sequences_ && contains(modes_, mode)), "sequence metrics require a PixVQA worker with FIPC/3.3");

    if (count > max_frames_) {
      throw WorkerError(ErrorCode::FrameLimit, "FIPC/3: buffer exceeds worker frame limit");
    }

    using Sides = std::vector<std::string>;
    const auto sides = options_.nr_sides == metrics::Sides::Both ? Sides{"left", "right"} : Sides{options_.nr_sides_name()};
    std::vector<std::string> selection;

    for (const auto& name : options_.expand(a.hdr() || b.hdr(), sequence)) {
      const auto& metric = fipc::contract(name);
      const bool distance = name == "vmaf" && options_.vmaf_distance != "auto";

      // Extension fields are only legal for a worker advertising the metric.
      if ((distance && !contains(modes_, "vmaf-distance")) || !contains(advertised_, name)) {
        result.scores.emplace_back();
        auto& skipped = result.scores.back();
        skipped.name = name;
        skipped.unavailable = (name == cambi || name == "vmaf") && deferred_ && !contains(advertised_, "vmaf") ? "libvmaf-unavailable" : "update-pixvqa";
        continue;
      }

      selection.push_back(name);
      plan.deferred |= deferred_ && (metric.deferred() || metric.sequence_only());

      // A sequence-only metric in a mixed frame request gets a single SKIP.
      if (!metric.independent() || minor_ < 2 || (metric.sequence_only() && (!sequence || !deferred_))) {
        plan.native.push_back(name);
        continue;
      }

      plan.independent.push_back({&metric, sides});
      plan.loads_model |= metric.side.asset != nullptr;
    }

    if (selection.empty()) {
      return false;
    }

    std::stable_sort(plan.independent.begin(), plan.independent.end(), [](const Plan::SideMetric& a, const Plan::SideMetric& b) { return a.metric->reply < b.metric->reply; });

    require_capability(!wide || extended_, "RGB48 requires a PixVQA worker with FIPC/3.1");
    require(extended_ || fipc::domain_error(a, b, "psnr").empty(), "different sample domains");

    if (plan.independent.empty()) {
      require_capability(!roi.empty(), "independent pictures require a PixVQA worker with FIPC/3.2");

      for (const auto* p : {&a, &b}) {
        validate_picture(*p, wide);
      }

      validate_size(roi, wide);
    }

    const auto rendition = "right-" + to_string(ctx.right_index + 1);

    std::vector<fipc::Field> fields{
        {"id", plan.id},
        {"mode", mode},
        {"count", to_string(count)},
        {"metrics", fipc::join(selection)},
        {"device", options_.device},
        {"threads", to_string(options_.threads)},

        {"width", to_string(roi.w)},
        {"height", to_string(roi.h)},
        {"format", wide ? "rgb48le" : "rgb24"},

        {"left", ctx.swapped ? rendition : "left"},
        {"right", ctx.swapped ? "left" : rendition},
        {"left-trc", extended_ ? a.transfer : "sdr"},
        {"right-trc", extended_ ? b.transfer : "sdr"},
        {"reference", "left"},

        {"timebase", "1:1000000"},
        {"fps-num", to_string(ctx.rate.num)},
        {"fps-den", to_string(ctx.rate.den)},
        {"fps-confidence", ctx.rate.num ? "estimated" : "unknown"},
    };

    if (extended_) {
      fields.insert(
          fields.end(),
          {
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
          });
    }

    if (sequence && plan.request(cvqa) && contains(modes_, "cvqa-mos")) {
      // Use the frozen pre-canvas heights in visual order, independent
      // of the size of the selected ROI and the other source.
      fields.emplace_back("mos-left-height", to_string(result.left_source.height));
      fields.emplace_back("mos-right-height", to_string(result.right_source.height));
    }

    if (plan.request(simple)) {
      // The SimpleVQA QCS capability also negotiates the trace when the
      // caller has disabled QCS. Old workers only understand POOLED.
      plan.trace_simple = contains(qcs_, simple);
      require_capability(plan.trace_simple || (options_.simple_step != "32" && !options_.ranges.count(simple)), "SimpleVQA windows or QCS ranges require an updated PixVQA worker");

      result.simple = fipc::SimpleSchedule::make(ctx.rate, plan.trace_simple && options_.simple_step != "native");
      result.simple_sampling = !plan.trace_simple ? "legacy" : result.simple.fixed ? "fixed" : "native";

      if (plan.trace_simple) {
        fields.emplace_back("simple-step", result.simple.fixed ? "32" : "native");
      }
    }

    if (contains(selection, cvvdp)) {
      plan.loads_model = true;
      fields.emplace_back("cvvdp-display", options_.cvvdp_display);
    }

    if (!plan.independent.empty() || sequence) {
      fields.emplace_back("nr-sides", plan.independent.empty() ? "none" : options_.nr_sides_name());
    }

    if (plan.deferred) {
      fields.emplace_back("deferred", "on");
    }

    if (options_.vmaf_distance != "auto" && contains(selection, "vmaf")) {
      fields.emplace_back("vmaf-distance", options_.vmaf_distance);
    }

    if (sequence) {
      std::vector<std::string> ranges;

      for (const auto& range : options_.ranges) {
        if (contains(selection, range.first)) {
          ranges.push_back(range.first + ":" + fipc::decimal(range.second.first) + ":" + fipc::decimal(range.second.second));
        }
      }

      result.qcs_enabled = options_.qcs && std::any_of(selection.begin(), selection.end(), [&](const std::string& name) { return fipc::supports_qcs(name, plan.trace_simple); });

      if (!ranges.empty()) {
        result.qcs_ranges = fipc::join(ranges);
      }

      fields.insert(
          fields.end(),
          {
              {"qcs", result.qcs_enabled ? "on" : "off"},
              {"ranges", ranges.empty() ? "none" : result.qcs_ranges},
              {"tick-us", to_string(ctx.rate.tick_us)},
              {"cvqa-interval", fipc::decimal(options_.cvqa_interval)},
          });
    }

    pipe_.send(fipc::encode("BEGIN", fields), Clock::now() + timeouts_.transfer);

    if (plan.loads_model) {
      stage_ = Stage::Loading;
    }

    return negotiate(result, plan, wide);
  }

  void exchange(uint64_t index, uint64_t count, const OwnedPair& pair, Plan& plan, Result& result) {
    const auto& id = plan.id;
    const auto& left = *pair.left;
    const auto& right = *pair.right;
    const auto& t = pair.timing;
    const bool wide = left.format == AV_PIX_FMT_RGB48LE;
    const bool midpoint = !plan.sequence || plan.schedule.midpoint(index, count);
    const auto paired = plan.native.empty() ? fipc::Rect{} : plan.roi;

    const auto lrect = midpoint || plan.every_left ? plan.left : paired;
    const auto rrect = midpoint || plan.every_right ? plan.right : paired;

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

    const bool complete = !plan.sequence || plan.schedule.complete(index);
    size_t pending = 0;

    for (auto& expected : plan.immediate) {
      expected.pending = !expected.sampled || complete;
      pending += expected.pending;
    }

    const bool inference = plan.inference || (complete && plan.schedule.step);
    const auto deadline = Clock::now() + (inference ? timeouts_.inference : timeouts_.scoring);
    std::string clamp;

    while (pending) {
      const auto reply = read(id, deadline);
      const auto& metric = reply.get("metric");
      const auto side = reply.fields.count("side") ? reply.get("side") : std::string{};

      auto expected = std::find_if(plan.immediate.begin(), plan.immediate.end(), [&](const Plan::Expected& entry) { return entry.pending && entry.name == metric && entry.side == side; });
      require(expected != plan.immediate.end(), "duplicate or unexpected score");

      const auto position = expected->sampled ? plan.schedule.sample_index(index) : index;
      require(reply.integer("index") == position, "wrong sample index");

      expected->pending = false;
      --pending;

      auto score = response::sample(reply, result, side);

      if (!score.clamp.empty()) {
        require(clamp.empty() || clamp == score.clamp, "inconsistent PU21 clamp status");
        clamp = score.clamp;
      }

      record_score(result, plan, position, std::move(score));
    }

    const auto ack = read(id, deadline);
    ack.check("ACK", {"id", "index"});
    require(ack.integer("index") == index, "wrong acknowledgement");
  }

  void record_score(Result& result, Plan& plan, uint64_t position, Score score) const {
    const bool exporting = options_.export_format != metrics::Export::Off;

    if (!score.unavailable.empty()) {
      plan.partial = true;
    }

    if (!plan.sequence) {
      if (exporting) {
        if (score.unavailable.empty()) {
          score.samples.push_back({position, score.value, score.raw, score.perfect});
        } else {
          score.excluded = 1;
          score.failures.push_back({position, score.unavailable});
        }
      }

      result.scores.push_back(std::move(score));
      return;
    }

    const auto found = std::find_if(result.scores.begin(), result.scores.end(), [&](const Score& entry) { return entry.name == score.name && entry.side == score.side; });

    require(found != result.scores.end() && found->unavailable.empty(), "unexpected trace");

    if (score.unavailable.empty()) {
      found->samples.push_back({position, score.value, score.raw, score.perfect});
      found->effective = score.effective;

      if (found->clamp.empty() || found->clamp == "none") {
        found->clamp = score.clamp;
      } else if (score.clamp != "none" && score.clamp != found->clamp) {
        found->clamp = "both";
      }
    } else {
      ++found->excluded;

      if (exporting) {
        found->failures.push_back({position, score.unavailable});
      }

      if (found->sample_error.empty()) {
        found->sample_error = score.unavailable;
      }
    }
  }

  // At END the worker sends one trace per deferred metric or SimpleVQA side.
  uint64_t read_trace(const std::string& metric, const std::string& side, uint64_t step, Plan& plan, Result& result) {
    const auto samples = result.timeline.size() / step;

    for (uint64_t i = 0; i < samples; ++i) {
      const auto reply = read(plan.id, Clock::now() + (i ? timeouts_.transfer : timeouts_.inference));
      const auto index = i * step;
      require(reply.get("metric") == metric && reply.integer("index") == index, "wrong deferred score");

      if (!side.empty()) {
        require(reply.get("side") == side, "wrong SimpleVQA side");
      }

      record_score(result, plan, index, response::sample(reply, result, side));
    }

    return samples;
  }

  void loaded(const Record& reply, Result& result, const std::string& metric) const {
    require(contains(advertised_, metric) && !result.has_model(metric), "unexpected loaded model");

    if (metric == cvvdp) {
      const auto display = result.id ? fipc::cvvdp_display(result.left, result.right, options_.cvvdp_display) : "auto";
      require(reply.get("display") == display, "wrong ColorVideoVDP display");
    }

    result.models.emplace(metric, response::model(reply, metric, options_.device));
  }

  void validate_size(fipc::Rect r, bool wide) const { require(r.fits() && static_cast<uint64_t>(std::max(r.w, r.h)) <= max_side_ && r.pixels() <= max_pixels_ && r.pixels() * (wide ? 6 : 3) <= max_bytes_, "picture exceeds worker limits"); }

  void validate_picture(const fipc::Picture& p, bool wide) const {
    require(contains(transfers_, p.hdr() ? p.transfer : "sdr"), "worker lacks required transfer");
    require(p.unsupported(wide ? 16 : 8).empty(), "worker accepted an unsupported picture");
  }

  bool negotiate(Result& result, Plan& plan, bool wide) {
    auto deadline = Clock::now() + (plan.loads_model ? timeouts_.load : timeouts_.transfer);

    for (;;) {
      auto reply = read(plan.id, deadline);

      if (reply.op == "SKIP") {
        Score skipped;
        skipped.name = reply.get("metric");

        if (auto* entry = plan.request(skipped.name)) {
          reply.check("SKIP", {"id", "metric", "side", "reason"});
          skipped.side = reply.get("side");
          skipped.windows = entry->metric->reply == MetricContract::Windowed && plan.trace_simple;

          deadline = Clock::now() + timeouts_.load;
          consume(entry->sides, skipped.side);
        } else {
          reply.check("SKIP", {"id", "metric", "reason"});
          consume(plan.native, skipped.name);
        }

        skipped.unavailable = reply.get("reason");
        require(skipped.unavailable != "none", "missing skip reason");
        result.scores.push_back(std::move(skipped));

        plan.partial = true;
        continue;
      }

      if (reply.op == "CAMBI") {
        reply.check("CAMBI", {"id", "libvmaf", "commit", "zimg", "depth"});
        const int depth = pixvqa::depth_8_or_10(result.left.rgb_depth);
        require(plan.active(cambi) && result.cambi.version.empty() && reply.integer("depth") == unsigned(depth), "unexpected CAMBI input or duplicate metadata");
        result.cambi = {reply.get("libvmaf"), reply.get("commit"), reply.get("zimg"), depth};
        continue;
      }

      if (reply.op == "VMAF") {
        require(plan.deferred && contains(plan.native, "vmaf"), "unsolicited VMAF model");

        response::vmaf(reply, result);
        continue;
      }

      if (reply.op == "CVVDP") {
        require(contains(plan.native, cvvdp), "unsolicited ColorVideoVDP model");

        loaded(reply, result, cvvdp);
        result.cvvdp_display = reply.get("display");

        deadline = Clock::now() + timeouts_.load;
        continue;
      }

      if (reply.op == "LOADED") {
        const auto& metric = reply.get("metric");
        require(plan.active(metric) && fipc::model_asset(metric), "unsolicited model load");

        loaded(reply, result, metric);
        deadline = Clock::now() + timeouts_.load;
        continue;
      }

      return accept(std::move(reply), result, plan, wide);
    }
  }

  // Immediate replies precede ACK. In a sequence the same order as ACCEPT
  // also determines the summaries to read after END.
  void expect_score(Plan& plan, Result& result, const MetricContract& metric, const std::string& side = {}) const {
    if (!metric.deferred() && !metric.sequence_only()) {
      plan.immediate.push_back({metric.name, side, plan.sequence && metric.reply == MetricContract::Calibrated});
    }

    if (!plan.sequence) {
      return;
    }

    result.scores.emplace_back();
    auto& score = result.scores.back();
    score.name = metric.name;
    score.side = side;
    score.windows = metric.reply == MetricContract::Windowed && plan.trace_simple;

    if (score.name == cvqa) {
      if (contains(modes_, "cvqa-mos")) {
        score.mos_height = side == "left" ? result.left_source.height : result.right_source.height;
      } else {
        score.mos_unavailable = "worker-unsupported";
      }
    }
  }

  bool accept(Record reply, Result& result, Plan& plan, bool wide) const {
    require(!result.vmaf.model.empty() == contains(plan.native, "vmaf"), "unexpected VMAF plan");
    require(!result.cvvdp_display.empty() == contains(plan.native, cvvdp), "unexpected ColorVideoVDP plan");
    require(plan.active(cambi) == !result.cambi.version.empty(), "unexpected CAMBI plan");

    const auto roi = plan.roi;
    const auto& limits = wide ? min_side48_ : min_side_;

    for (const auto& metric : plan.native) {
      require(!roi.empty(), "worker accepted an empty region");
      require(fipc::domain_error(result.left, result.right, metric).empty(), "worker accepted an incompatible sample domain");

      const auto& contract = fipc::contract(metric);
      require(!contract.independent(), "unexpected independent metric");

      if (contract.deferred()) {
        require(plan.deferred && (plan.sequence || !contract.sequence_only()), "unexpected deferred metric");
      } else {
        require(wide || (roi.w % 2 == 0 && roi.h % 2 == 0), "worker accepted an unaligned region");
        require(limits.count(contract.size_key) && static_cast<uint64_t>(std::min(roi.w, roi.h)) >= limits.at(contract.size_key), "unsupported metric or invalid region");
      }

      expect_score(plan, result, contract);
    }

    auto accepted = plan.native;
    bool native_device = !plan.native.empty();

    plan.inference = result.has_model(cvvdp);

    for (const auto& entry : plan.independent) {
      const auto& metric = *entry.metric;
      const bool active = !entry.sides.empty();
      require(result.has_model(metric.name) == (active && metric.side.asset), "unexpected model plan");

      if (!active) {
        continue;
      }

      accepted.emplace_back(metric.name);
      native_device |= !metric.side.asset;

      if (plan.sequence && metric.reply == MetricContract::Calibrated) {
        plan.schedule.step = result.context.rate.interval(options_.cvqa_interval);
        require(plan.schedule.step && plan.schedule.step <= max_frames_ / metric.side.minimum, "invalid sample interval");
      } else if (metric.side.asset) {
        plan.inference = true;
      }

      for (const auto& side : entry.sides) {
        expect_score(plan, result, metric, side);
      }
    }

    if (accepted.empty()) {
      require(result.models.empty(), "loaded a skipped metric");
      done(reply, "0", "0", "unavailable");
      return false;
    }

    // Consume only negotiated extensions. The remaining fields must match
    // the base ACCEPT record exactly.
    for (const auto& entry : plan.independent) {
      const auto& metric = *entry.metric;
      require(reply.get(metric.side.key) == Plan::side_list(entry.sides), std::string("wrong ") + metric.label + " sides");
      reply.fields.erase(metric.side.key);
    }

    require(reply.get("metrics") == fipc::join(accepted), "wrong accepted metrics");

    if (native_device) {
      result.device = reply.get("device");

      const bool vmaf_only = plan.native.size() == 1 && plan.native.front() == "vmaf";
      require(result.device == "cpu" && (!plan.independent.empty() || plan.loads_model || vmaf_only || options_.device == "auto" || options_.device == "cpu"), "unexpected worker device");
    } else {
      require(reply.get("device") == "none", "unexpected native device");
    }

    if (plan.sequence) {
      if (options_.qcs) {
        for (const auto& name : accepted) {
          require_capability(!fipc::supports_qcs(name, plan.trace_simple) || contains(qcs_, name), "worker lacks requested QCS capability");
        }
      }

      require(reply.integer("cvqa-step") == plan.schedule.step, "wrong sample interval");

      reply.fields.erase("cvqa-step");
    }

    if (const auto* windows = plan.request(simple)) {
      const auto step = windows->sides.empty() ? 0 : result.simple.step;

      if (plan.trace_simple) {
        require(reply.integer("simple-step") == step, "wrong SimpleVQA step");

        reply.fields.erase("simple-step");
      }

      require(windows->sides.empty() || (step && step <= max_frames_ / result.simple.minimum()), "unexpected SimpleVQA plan");
    }

    if (!plan.independent.empty() || plan.sequence) {
      if (!plan.request(cvqa)) {
        require(reply.get("nr-sides") == "none", "unexpected learned metric plan");
        reply.fields.erase("nr-sides");
      }

      reply.check("ACCEPT", {"id", "metrics", "device", "left-region", "right-region"});
    } else {
      reply.check("ACCEPT", {"id", "metrics", "device"});
    }

    // Reconstruct both payloads from our snapshot. Never accept a worker's
    // request for extra pixels, pitch padding or an unselected side.
    auto region = [&](const fipc::Picture& p, const std::string& side, bool& every_frame) {
      auto rect = plan.native.empty() ? fipc::Rect{} : roi;
      bool selected = false;

      for (const auto& entry : plan.independent) {
        if (contains(entry.sides, side)) {
          require(entry.metric->side_error(p).empty(), std::string("invalid input for ") + entry.metric->label);
          selected = true;
          every_frame |= entry.metric->reply != MetricContract::Calibrated;
        }
      }

      if (selected) {
        require(fipc::nr_error(p, wide ? 16 : 8, rect).empty(), "invalid no-reference region or transfer");
        rect = rect.joined(p.nr);
      }

      if (!rect.empty()) {
        validate_picture(p, wide);
        validate_size(rect, wide);
        require(p.active.contains(rect), "payload includes padding");
      }

      if (!plan.independent.empty() || plan.sequence) {
        require(reply.get(side + "-region") == rect.str(), "incorrect payload region");
      }

      return rect;
    };

    plan.left = region(result.left, "left", plan.every_left);
    plan.right = region(result.right, "right", plan.every_right);

    return true;
  }

  Record read(const std::string& id, Clock::time_point deadline) {
    auto reply = fipc::parse(pipe_.line(deadline));
    require(reply.get("id") == id, "wrong job id");

    return reply;
  }

  static void consume(std::vector<std::string>& remaining, const std::string& metric) {
    const auto it = std::find(remaining.begin(), remaining.end(), metric);
    require(it != remaining.end(), "duplicate or unexpected metric");

    remaining.erase(it);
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
  bool extended_{false}, sequences_{false}, deferred_{false};
  uint64_t minor_{0};
  uint64_t max_side_{0}, max_bytes_{0}, max_pixels_{0}, max_frames_{0};
  std::vector<std::string> advertised_, transfers_, modes_, qcs_;
  std::map<std::string, uint64_t> min_side_, min_side48_;
  std::string worker_, protocol_, version_, build_;
};

}  // namespace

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
  const bool nr = context.mode == Mode::Frame ? options.frame_nr() : options.sequence_nr();
  const auto& roi = context.region;

  error = {};

  const auto* left = view.left;
  const auto* right = view.right;

  const bool empty = !roi.x && !roi.y && !roi.w && !roi.h;

  if (!left || !right || left->format != right->format || left->width != right->width || left->height != right->height || (!(nr && empty) && (!valid(left, roi) || !valid(right, roi))) ||
      (nr && (!valid(left, {0, 0, left->width, left->height}) || !valid(right, {0, 0, right->width, right->height})))) {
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

    if (nr) {
      continue;  // A bad color tag need only disqualify one side.
    }

    const auto reason = side->unsupported(left->format == AV_PIX_FMT_RGB24 ? 8 : 16);
    if (!reason.empty()) {
      error = side == &a ? Error{ErrorCode::ReferenceColor, "reference " + reason} : Error{ErrorCode::TestColor, "test " + reason};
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

const char* Score::kind(Mode mode) const {
  if (pooled_only()) {
    return "pooled-only";
  }

  if (windows) {
    return "window";
  }

  if (mode == Mode::Frame) {
    return frame_estimate() ? "single-frame-estimate" : "frame";
  }

  const auto& metric = fipc::contract(name);
  if (metric.scale == MetricContract::Jod) {
    return "jod-equivalent";
  }

  return metric.interval_samples() ? "sampled" : "per-frame";
}

const char* Score::pooling() const {
  const auto& metric = fipc::contract(name);
  return metric.reply == MetricContract::Windowed && !windows ? "sequence-regression" : metric.pooling;
}

std::string Result::effective_transfer(const Score& score) const {
  if (!score.effective.empty()) {
    return score.effective;
  }

  const auto& metric = fipc::contract(score.name);

  // The worker can confirm the input representation before a deferred trace fails.
  if (!score.unavailable.empty()) {
    const bool confirmed = (metric.signal == MetricContract::Display420 && !vmaf.model.empty()) || (metric.signal == MetricContract::DisplayRgb && fipc::cvvdp_renders_pq(cvvdp_display));

    if (!confirmed) {
      return {};
    }
  }

  return metric.effective(score.side == "right" ? right : left, cvvdp_display);
}

bool Result::experimental(const Score& score) const {
  const auto* transfer = fipc::contract(score.name).side.experimental_transfer;
  return transfer && score.unavailable.empty() && effective_transfer(score) == transfer;
}

const char* Result::status() const {
  if (!error.empty()) {
    return "failed";
  }

  bool usable = false, partial = short_eof;

  for (const auto& score : scores) {
    usable |= score.unavailable.empty() || !score.samples.empty();
    partial |= !score.unavailable.empty() || score.excluded != 0 || (!score.qcs_unavailable.empty() && score.qcs_unavailable != "disabled" && !(score.windows && score.qcs_unavailable == "need-two-samples" && score.samples.size() == 1));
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
