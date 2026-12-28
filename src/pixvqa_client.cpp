#include "pixvqa_client.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <SDL3/SDL_cpuinfo.h>
#include <utility>
extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
}
#include "frame_metadata.h"
#include "metrics_export.h"
#include "pixvqa/fipc.hpp"
#include "pixvqa_process.h"
#include "string_utils.h"

namespace pixvqa_ipc {
namespace {
using fipc::Record;
using fipc::require;
using std::to_string;
using Clock = Process::Clock;
const std::string cvqa = "cvqa-hdr-nr";
const std::string simple = "simplevqa";
const std::string chip = "hdr-chipqa";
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

enum class Next { Pair, End, Cancel };
using Source = std::function<Next(OwnedPair&)>;

uint64_t span(const Timing& first, const Timing& last) {
  if (first.pts == AV_NOPTS_VALUE || last.pts == AV_NOPTS_VALUE || last.duration <= 0) return 0;
  const auto elapsed = static_cast<uint64_t>(last.pts) - static_cast<uint64_t>(first.pts);
  require(last.pts >= first.pts && elapsed <= UINT64_MAX - last.duration, "invalid comparison span");
  return elapsed + last.duration;
}

bool contains(const std::vector<std::string>& values, const std::string& value) {
  return std::find(values.begin(), values.end(), value) != values.end();
}

bool valid(const AVFrame* frame, const SDL_Rect& roi) {
  if (!frame || (frame->format != AV_PIX_FMT_RGB24 && frame->format != AV_PIX_FMT_RGB48LE)) return false;
  const int64_t bytes = frame->format == AV_PIX_FMT_RGB24 ? 3 : 6;
  if (!frame->buf[0] || !frame->data[0] ||
      frame->width <= 0 || frame->height <= 0 || frame->linesize[0] < bytes * frame->width ||
      roi.x < 0 || roi.y < 0 || roi.w <= 0 || roi.h <= 0 ||
      roi.x > frame->width - roi.w || roi.y > frame->height - roi.h) return false;
  // The player's pool may align data[0] away from the start of buf[0].
  const auto offset = reinterpret_cast<uintptr_t>(frame->data[0]) - reinterpret_cast<uintptr_t>(frame->buf[0]->data);
  const uint64_t end = uint64_t(roi.y + roi.h - 1) * frame->linesize[0] + uint64_t(roi.x + roi.w) * bytes;
  return offset <= frame->buf[0]->size && end <= frame->buf[0]->size - offset;
}

std::string pts(const AVFrame& frame) {
  return frame.pts == AV_NOPTS_VALUE ? "unknown" : to_string(frame.pts);
}

class Session {
 public:
  Session(const metrics::Options& options, const Timeouts& timeouts, const std::atomic<bool>& interrupt, std::atomic<Stage>& stage)
      : options_(options), timeouts_(timeouts), pipe_(interrupt), stage_(stage) {}

  void connect(Result& result) {
    if (!pipe_.running()) {
      const auto path = pipe_.open(options_.executable, options_.worker_diagnostics);
      const auto hello = fipc::parse(pipe_.line(Clock::now() + timeouts_.startup));
      const std::initializer_list<const char*> extra = {
          "max-pixels", "alignment48", "min48-psnr", "min48-ssim", "min48-msssim"};
      const auto minor = hello.integer("minor", 4);
      extended_ = minor >= 1;
      independent_ = minor >= 2;
      sequences_ = minor >= 3;
      deferred_ = minor >= 4;
      hello.check("READY", {"minor", "version", "build", "formats", "modes", "max-side", "max-bytes", "max-frames",
                            "devices", "metrics", "models", "loaded", "qcs", "transfer", "alignment", "min-psnr", "min-ssim", "min-msssim"},
                  extended_ ? extra : std::initializer_list<const char*>{});
      const auto formats = fipc::list(hello.get("formats"));
      transfers_ = fipc::list(hello.get("transfer"));
      require(contains(formats, "rgb24") && contains(fipc::list(hello.get("modes")), "frame") &&
                  contains(transfers_, "sdr") && contains(fipc::list(hello.get("devices")), "cpu"), "worker lacks the SDR frame profile");
      max_side_ = hello.integer("max-side");
      max_bytes_ = hello.integer("max-bytes");
      max_pixels_ = extended_ ? hello.integer("max-pixels") : max_bytes_ / 3;
      require(max_side_ && max_bytes_ && max_pixels_ && hello.integer("max-frames") && hello.integer("alignment") == 2, "invalid worker limits");
      if (extended_) require(contains(formats, "rgb48le") && hello.integer("alignment48") == 1, "invalid RGB48 profile");
      advertised_ = fipc::list(hello.get("metrics"));
      modes_ = fipc::list(hello.get("modes"));
      qcs_ = sequences_ ? fipc::list(hello.get("qcs")) : std::vector<std::string>{};
      max_frames_ = hello.integer("max-frames");
      for (const auto* name : {"psnr", "ssim", "msssim"}) {
        const auto min = hello.integer(std::string("min-") + name, max_side_);
        const bool psnr = std::string(name) == "psnr";
        require(min >= (psnr ? 2u : 22u), "invalid minimum dimensions");
        min_side_[name] = min;
        if (extended_) {
          const auto min48 = hello.integer(std::string("min48-") + name, max_side_);
          require(min48 >= (psnr ? 1u : 11u), "invalid RGB48 minimum dimensions");
          min_side48_[name] = min48;
          min_side48_[std::string("pu21-") + name] = min48;
        }
      }
      protocol_ = "FIPC/3." + to_string(minor);
      version_ = hello.get("version");
      build_ = hello.get("build");
      worker_ = path + " " + hello.get("version") + " (" + hello.get("build") + "), formats=" + hello.get("formats") +
                ", metrics=" + hello.get("metrics") + ", native-devices=" + hello.get("devices") +
                ", configured-models=" + hello.get("models");
    }
    result.worker = worker_;
    result.protocol = protocol_;
    result.version = version_;
    result.build = build_;
  }

  void preload(Result& result, ModelEligibility eligible) {
    const auto request = [&](const std::string& metric, ModelInfo& model) {
      stage_ = Stage::Loading;
      std::vector<fipc::Field> fields{{"id", "0"}, {"metric", metric}, {"device", metric == chip ? "cpu" : options_.device},
                                      {"threads", to_string(options_.threads)}};
      if (metric == chip) fields.emplace_back("nr-sides", options_.nr_sides_name());
      pipe_.send(fipc::encode("PRELOAD", fields), Clock::now() + timeouts_.transfer);
      const auto reply = read("0", Clock::now() + timeouts_.load);
      if (reply.op == "SKIP") {
        reply.check("SKIP", {"id", "metric", "reason"});
        require(reply.get("metric") == metric, "wrong preload metric");
        model.unavailable = reply.get("reason");
      } else {
        loaded(reply, model, metric);
        if (metric == cvvdp) require(reply.get("display") == "auto", "unexpected preload display");
      }
    };
    const auto selected = options_.expand(eligible.hdr, true);
    if (independent_ && eligible.cvqa && contains(selected, cvqa)) request(cvqa, result.model);
    if (deferred_ && eligible.simple && contains(selected, simple)) request(simple, result.simple_model);
    if (deferred_ && contains(advertised_, cvvdp) && contains(selected, cvvdp)) request(cvvdp, result.cvvdp_model);
    if (deferred_ && contains(modes_, "chipqa-preload") && contains(advertised_, chip) && contains(selected, chip))
      request(chip, result.chip_model);
  }

  void score(Result& result, OwnedPair pair, uint64_t count, const Source& next, std::atomic<size_t>& processed) {
    const auto& left = *pair.left;
    const auto& ctx = result.context;
    const auto& a = result.left;
    const auto& b = result.right;
    const fipc::Rect roi{ctx.region.x, ctx.region.y, ctx.region.w, ctx.region.h};
    const bool wide = left.format == AV_PIX_FMT_RGB48LE;
    const bool sequence = ctx.mode != Mode::Frame;
    const auto mode = !sequence ? "frame" : ctx.mode == Mode::Buffer ? "buffer" : "capture";
    require(!sequence || (sequences_ && contains(modes_, mode)), "sequence metrics require a PixVQA worker with FIPC/3.3");
    require(count <= max_frames_, "buffer exceeds worker frame limit");
    auto selection = options_.expand(a.hdr() || b.hdr(), sequence);
    // Capabilities are additive within FIPC/3.4. Never silently substitute
    // the default model when an older worker lacks a requested override.
    const auto unsupported = [&](const std::string& metric) {
      if (!contains(selection, metric)) return;
      Score skipped;
      skipped.name = metric;
      skipped.unavailable = metric == cambi && !contains(advertised_, "vmaf") ? "libvmaf-unavailable" : "update-pixvqa";
      result.scores.push_back(std::move(skipped));
      consume(selection, metric);
    };
    if (options_.vmaf_distance != "auto" && !contains(modes_, "vmaf-distance")) unsupported("vmaf");
    for (const auto& metric : {cvvdp, chip, cambi})
      if (!deferred_ || !contains(advertised_, metric)) unsupported(metric);
    if (selection.empty()) return;
    const bool wants_cvqa = independent_ && contains(selection, cvqa);
    const bool wants_simple = sequence && deferred_ && contains(selection, simple);
    const bool wants_mos = sequence && wants_cvqa && contains(modes_, "cvqa-mos");
    const bool wants_chip = sequence && contains(selection, chip);
    const bool wants_cambi = contains(selection, cambi);
    const bool nr = wants_cambi || wants_cvqa || wants_simple || wants_chip;
    require(!wide || extended_, "RGB48 requires a PixVQA worker with FIPC/3.1");
    require(extended_ || fipc::domain_error(a, b, "psnr").empty(), "different sample domains");
    if (!nr) {
      require(!roi.empty(), "independent pictures require a PixVQA worker with FIPC/3.2");
      for (const auto* p : {&a, &b}) validate_picture(*p, wide);
      validate_size(roi, wide);
    }
    const auto id = to_string(result.id);
    const auto rendition = "right-" + to_string(ctx.right_index + 1);
    std::vector<fipc::Field> fields{
        {"id", id}, {"mode", mode}, {"count", to_string(count)}, {"metrics", fipc::join(selection)},
        {"device", options_.device}, {"threads", to_string(options_.threads)},
        {"width", to_string(roi.w)}, {"height", to_string(roi.h)}, {"format", wide ? "rgb48le" : "rgb24"},
        {"left", ctx.swapped ? rendition : "left"}, {"right", ctx.swapped ? "left" : rendition},
        {"left-trc", extended_ ? a.transfer : "sdr"}, {"right-trc", extended_ ? b.transfer : "sdr"},
        {"reference", "left"}, {"timebase", "1:1000000"}, {"fps-num", to_string(ctx.rate.num)},
        {"fps-den", to_string(ctx.rate.den)}, {"fps-confidence", ctx.rate.num ? "estimated" : "unknown"}};
    if (extended_) {
      fields.insert(fields.end(), {
          {"canvas", to_string(left.width) + ":" + to_string(left.height)}, {"roi", roi.str()},
          {"left-active", a.active.str()}, {"right-active", b.active.str()},
          {"left-nr", a.nr.str()}, {"right-nr", b.nr.str()},
          {"left-color", a.color()}, {"right-color", b.color()},
          {"left-levels", a.levels()}, {"right-levels", b.levels()}});
    }
    Plan plan;
    plan.native = selection;
    plan.nr = nr;
    plan.sequence = sequence;
    plan.exporting = options_.export_format != metrics::Export::Off;
    plan.simple_requested = wants_simple;
    plan.chip_requested = wants_chip;
    plan.cambi_requested = wants_cambi;
    plan.perceptual = contains(selection, cvvdp);
    plan.deferred = deferred_ && (contains(selection, simple) || contains(selection, chip) || std::any_of(selection.begin(), selection.end(), fipc::deferred));
    std::vector<std::string> sides;
    if (nr) {
      if (options_.nr_sides != metrics::Sides::Right) sides.push_back("left");
      if (options_.nr_sides != metrics::Sides::Left) sides.push_back("right");
    }
    if (wants_cambi) {
      consume(plan.native, cambi);
      plan.cambi_sides = sides;
    }
    if (wants_cvqa) {
      consume(plan.native, cvqa);
      plan.sides = sides;
      if (wants_mos) {
        // Use the frozen pre-canvas heights in visual order, independent
        // of the size of the selected ROI and the other source.
        fields.emplace_back("mos-left-height", to_string(result.left_source.height));
        fields.emplace_back("mos-right-height", to_string(result.right_source.height));
      }
    }
    if (wants_simple) {
      consume(plan.native, simple);
      plan.simple_sides = sides;
      // The SimpleVQA QCS capability also negotiates the trace when the
      // caller has disabled QCS. Old workers only understand POOLED.
      plan.trace_simple = contains(qcs_, simple);
      require(plan.trace_simple || (options_.simple_step != "32" && !options_.ranges.count(simple)),
              "SimpleVQA windows or QCS ranges require an updated PixVQA worker");
      result.simple = fipc::SimpleSchedule::make(ctx.rate, plan.trace_simple && options_.simple_step != "native");
      result.simple_sampling = !plan.trace_simple ? "legacy" : result.simple.fixed ? "fixed" : "native";
      if (plan.trace_simple) fields.emplace_back("simple-step", result.simple.fixed ? "32" : "native");
    }
    if (wants_chip) {
      consume(plan.native, chip);
      plan.chip_sides = sides;
    }
    if (plan.perceptual) fields.emplace_back("cvvdp-display", options_.cvvdp_display);
    if (nr || sequence) fields.emplace_back("nr-sides", Plan::side_list(sides));
    if (plan.deferred) fields.emplace_back("deferred", "on");
    if (options_.vmaf_distance != "auto" && contains(selection, "vmaf"))
      fields.emplace_back("vmaf-distance", options_.vmaf_distance);
    if (sequence) {
      std::vector<std::string> ranges;
      for (const auto& range : options_.ranges) {
        if (contains(selection, range.first)) {
          ranges.push_back(range.first + ":" + fipc::decimal(range.second.first) + ":" + fipc::decimal(range.second.second));
        }
      }
      result.qcs_enabled = options_.qcs && (plan.trace_simple || wants_cvqa || !plan.native.empty());
      if (!ranges.empty()) result.qcs_ranges = fipc::join(ranges);
      fields.insert(fields.end(), {{"qcs", result.qcs_enabled ? "on" : "off"}, {"ranges", ranges.empty() ? "none" : result.qcs_ranges},
                                   {"tick-us", to_string(ctx.rate.tick_us)}, {"cvqa-interval", fipc::decimal(options_.cvqa_interval)}});
    }
    pipe_.send(fipc::encode("BEGIN", fields), Clock::now() + timeouts_.transfer);
    if (plan.loads_model()) stage_ = Stage::Loading;
    if (!negotiate(id, result, plan, roi, wide)) return;
    stage_ = Stage::Scoring;

    const auto first_accepted = result.scores.size();
    if (sequence) {
      for (const auto& metric : plan.native) {
        result.scores.emplace_back();
        result.scores.back().name = metric;
      }
      for (const auto& metric : {cambi, cvqa, simple, chip}) {
        for (const auto& side : plan.selected_sides(metric)) {
          result.scores.emplace_back();
          auto& score = result.scores.back();
          score.name = metric;
          score.side = side;
          if (metric == cvqa) {
            if (wants_mos) score.mos_height = side == "left" ? result.left_source.height : result.right_source.height;
            else score.mos_unavailable = "worker-unsupported";
          }
          score.windows = metric == simple && plan.trace_simple;
        }
      }
    }

    bool cancel = false;
    for (uint64_t index = 0;; ++index) {
      require(index < max_frames_, "worker frame limit reached");
      exchange(id, index, count, roi, pair, plan, result);
      result.timeline.push_back(pair.timing);
      pair = {};  // Release both retained buffers before waiting for more input.
      processed = index + 1;
      if (count && index + 1 == count) break;
      const auto status = next(pair);
      if (status == Next::Pair) continue;
      cancel = status == Next::Cancel;
      break;
    }
    const auto frames = to_string(result.timeline.size());
    result.span_us = span(result.timeline.front(), result.timeline.back());
    stage_ = Stage::Finishing;
    const auto finish = Clock::now() + timeouts_.transfer;
    if (cancel) {
      pipe_.send(fipc::encode("CANCEL", {{"id", id}}), finish);
    } else {
      pipe_.send(fipc::encode("END", {{"id", id}, {"count", frames}}), finish);
      for (const auto& metric : plan.native) {
        if (!fipc::deferred(metric)) continue;
        for (size_t index = 0; index < result.timeline.size(); ++index) {
          const auto reply = read(id, Clock::now() + (index ? timeouts_.transfer : timeouts_.inference));
          require(reply.get("metric") == metric && reply.integer("index") == index, "wrong deferred score");
          Score score;
          score.name = metric;
          std::string clamp;
          native_score(reply, score, clamp, result);
          record_score(result, plan, index, std::move(score));
        }
      }
      if (sequence) {
        for (size_t i = first_accepted; i < result.scores.size(); ++i) {
          auto& score = result.scores[i];
          if (score.windows) {
            simple_trace(id, score, plan, result);
            continue;
          }
          const auto reply = read(id, Clock::now() + timeouts_.inference);
          if (score.pooled_only()) pooled(reply, score, plan, result);
          else summary(reply, score, plan, result.timeline.size());
        }
      }
    }
    done(read(id, Clock::now() + timeouts_.transfer), frames, result.span_us ? to_string(result.span_us) : "unknown",
         cancel ? "cancelled" : plan.partial ? "partial" : "ok");
  }

  void invalidate() { pipe_.close(false); }

 private:
  struct Plan {
    bool nr{false}, partial{false}, sequence{false}, deferred{false}, simple_requested{false}, exporting{false};
    bool trace_simple{false}, chip_requested{false}, cambi_requested{false}, perceptual{false};
    fipc::Schedule schedule;
    std::vector<std::string> native, sides, simple_sides, chip_sides, cambi_sides;
    std::vector<std::string>& selected_sides(const std::string& metric) {
      if (metric == cambi) return cambi_sides;
      require(metric == cvqa || metric == simple || metric == chip, "unknown no-reference metric");
      return metric == cvqa ? sides : metric == simple ? simple_sides : chip_sides;
    }
    bool loads_model() const { return !sides.empty() || simple_requested || chip_requested || perceptual; }
    bool every_frame(const std::string& side) const {
      return contains(cambi_sides, side) || contains(simple_sides, side) || contains(chip_sides, side);
    }
    fipc::Rect left, right;
    bool empty() const { return native.empty() && sides.empty() && simple_sides.empty() && chip_sides.empty() && cambi_sides.empty(); }
    static std::string side_list(const std::vector<std::string>& sides) {
      return sides.empty() ? "none" : sides.size() == 2 ? "both" : sides.front();
    }
  };

  void exchange(const std::string& id, uint64_t index, uint64_t count, fipc::Rect roi,
                const OwnedPair& pair, Plan& plan, Result& result) {
    const auto& left = *pair.left;
    const auto& right = *pair.right;
    const auto& t = pair.timing;
    const bool wide = left.format == AV_PIX_FMT_RGB48LE;
    const bool midpoint = !plan.sequence || plan.schedule.midpoint(index, count);
    const auto paired = plan.native.empty() ? fipc::Rect{} : roi;
    const auto lrect = midpoint || plan.every_frame("left") ? plan.left : paired;
    const auto rrect = midpoint || plan.every_frame("right") ? plan.right : paired;
    pipe_.send(fipc::encode("FRAME", {{"id", id}, {"index", to_string(index)}, {"pts", t.pts == AV_NOPTS_VALUE ? "unknown" : to_string(t.pts)},
                                      {"duration", to_string(std::max<int64_t>(0, t.duration))},
                                      {"left-pts", pts(left)}, {"right-pts", pts(right)}, {"left-key", FrameMetadata::make_frame_key(&left)}, {"right-key", FrameMetadata::make_frame_key(&right)},
                                      {"left-bytes", to_string(lrect.pixels() * (wide ? 6 : 3))},
                                      {"right-bytes", to_string(rrect.pixels() * (wide ? 6 : 3))}}),
               Clock::now() + timeouts_.transfer);
    send_picture(left, lrect);
    send_picture(right, rrect);

    auto native = plan.native;
    native.erase(std::remove_if(native.begin(), native.end(), fipc::deferred), native.end());
    auto banding = plan.cambi_sides;
    auto sides = !plan.sequence || plan.schedule.complete(index) ? plan.sides : std::vector<std::string>{};
    const bool inference = !sides.empty() || !plan.simple_sides.empty() || !plan.chip_sides.empty() || plan.perceptual;
    const auto deadline = Clock::now() + (inference ? timeouts_.inference : timeouts_.scoring);
    std::string clamp;
    while (!native.empty() || !sides.empty() || !banding.empty()) {
      const auto reply = read(id, deadline);
      const auto position = reply.integer("index");
      Score score;
      score.name = reply.get("metric");
      if (plan.nr && (score.name == cvqa || score.name == cambi)) {
        const bool sampled = score.name == cvqa && plan.sequence;
        require(position == (sampled ? plan.schedule.sample_index(index) : index), "wrong independent sample index");
        score.side = reply.get("side");
        consume(score.name == cambi ? banding : sides, score.side);
        const auto& p = score.side == "left" ? result.left : result.right;
        if (reply.op == "ERROR") {
          reply.check("ERROR", {"id", "index", "metric", "side", "reason"});
          score.unavailable = reply.get("reason");
        } else if (score.name == cambi) {
          reply.check("SCORE", {"id", "index", "metric", "side", "source", "effective", "value"});
          score.effective = reply.get("effective");
          score.value = parse_strict_double(reply.get("value"));
          require(reply.get("source") == p.transfer && score.effective == fipc::cambi_eotf(p) && score.value >= 0,
                  "invalid CAMBI transfer or score");
        } else {
          reply.check("SCORE", {"id", "index", "metric", "side", "kind", "source", "effective",
                                "raw", "value", "rss", "allocated", "reserved"});
          score.effective = reply.get("effective");
          require(reply.get("kind") == (plan.sequence ? "sample" : "single-frame") && reply.get("source") == p.transfer &&
                  score.effective == fipc::effective_transfer(p), "wrong estimate type or transfer");
          score.raw = parse_strict_double(reply.get("raw"));
          score.value = parse_strict_double(reply.get("value"));
          memory(reply, result.model);
        }
      } else {
        require(position == index, "wrong sample index");
        consume(native, score.name);
        native_score(reply, score, clamp, result);
      }
      record_score(result, plan, position, std::move(score));
    }
    const auto ack = read(id, deadline);
    ack.check("ACK", {"id", "index"});
    require(ack.integer("index") == index, "wrong acknowledgement");
  }

  static void record_score(Result& result, Plan& plan, uint64_t position, Score score) {
    if (!score.unavailable.empty()) plan.partial = true;
    if (!plan.sequence) {
      if (plan.exporting) {
        if (score.unavailable.empty()) score.samples.push_back({position, score.value, score.raw, score.perfect});
        else {
          score.excluded = 1;
          score.failures.push_back({position, score.unavailable});
        }
      }
      result.scores.push_back(std::move(score));
      return;
    }
    const auto found = std::find_if(result.scores.begin(), result.scores.end(), [&](const Score& entry) {
      return entry.name == score.name && entry.side == score.side;
    });
    require(found != result.scores.end() && found->unavailable.empty(), "unexpected trace");
    if (score.unavailable.empty()) {
      found->samples.push_back({position, score.value, score.raw, score.perfect});
      found->effective = score.effective;
      if (found->clamp.empty() || found->clamp == "none") found->clamp = score.clamp;
      else if (score.clamp != "none" && score.clamp != found->clamp) found->clamp = "both";
    } else {
      ++found->excluded;
      if (plan.exporting) found->failures.push_back({position, score.unavailable});
      if (found->sample_error.empty()) found->sample_error = score.unavailable;
    }
  }

  void simple_trace(const std::string& id, Score& score, Plan& plan, Result& result) {
    // At END the worker flushes one entire side before the next. The
    // window is anchored at the spatial frame, including after a swap.
    const auto step = result.simple.step;
    const auto frames = result.timeline.size();
    score.spatial_samples = frames / step;
    for (uint64_t i = 0; i < score.spatial_samples; ++i) {
      const auto reply = read(id, Clock::now() + (i ? timeouts_.transfer : timeouts_.inference));
      const auto index = i * step;
      require(reply.get("metric") == simple && reply.get("side") == score.side && reply.integer("index") == index,
              "wrong SimpleVQA prediction");
      Score window;
      window.name = simple;
      window.side = score.side;
      if (reply.op == "ERROR") {
        reply.check("ERROR", {"id", "index", "metric", "side", "reason"});
        window.unavailable = reply.get("reason");
      } else {
        reply.check("SCORE", {"id", "index", "metric", "side", "value"});
        window.value = parse_strict_double(reply.get("value"));
      }
      record_score(result, plan, index, std::move(window));
    }
    const auto reply = read(id, Clock::now() + timeouts_.inference);
    memory(reply, result.simple_model);
    summary(reply, score, plan, frames);
    if (!score.unavailable.empty()) {
      require(score.samples.empty(), "partial SimpleVQA regression trace");
      return;
    }
    require(!score.excluded && score.samples.size() >= result.simple.minimum(), "incomplete SimpleVQA windows");
    double total = 0, magnitude = 0;
    for (const auto& sample : score.samples) {
      total += sample.value;
      magnitude += std::abs(sample.value);
    }
    // torch.mean reduces in FP32, in an order specific to the device.
    const double n = score.samples.size();
    require(std::abs(score.value - total / n) <= 32 * std::numeric_limits<float>::epsilon() * std::max(1., magnitude / n),
            "inconsistent SimpleVQA mean");
  }

  static void pooled(const Record& reply, Score& score, Plan& plan, Result& result) {
    reply.check("POOLED", {"id", "metric", "side", "samples", "value", "reason", "rss", "allocated", "reserved"});
    require(reply.get("metric") == score.name && reply.get("side") == score.side, "wrong pooled metric");
    const bool is_chip = score.name == chip;
    if (is_chip) {
      require(reply.integer("samples") == result.timeline.size(), "wrong HDR-ChipQA frame count");
      memory(reply, result.chip_model);
    } else {
      const auto step = result.context.rate.interval(1);
      score.spatial_samples = reply.integer("samples");
      require(step && score.spatial_samples == result.timeline.size() / step, "wrong spatial sample count");
      memory(reply, result.simple_model);
    }
    if (reply.get("reason") == "none") {
      require(is_chip ? result.timeline.size() >= 5 : score.spatial_samples >= 8, "insufficient samples");
      score.value = parse_strict_double(reply.get("value"));
    } else {
      require(reply.get("value") == "none", "unexpected pooled score");
      score.unavailable = reply.get("reason");
      plan.partial = true;
    }
  }

  static void read_mos(const Record& reply, Score& score) {
    const auto height = score.mos_height;
    require(reply.integer("mos-height") == static_cast<uint64_t>(height), "wrong MOS source height");
    const auto& why = reply.get("mos-reason");
    if (why != "none") {
      require(reply.get("estimated-mos") == "none" && reply.get("mos-method") == "none" &&
              reply.get("mos-version") == "none" && why == (score.unavailable.empty() ? "calibration-unavailable" : score.unavailable),
              "inconsistent MOS status");
      score.mos_unavailable = why;
      return;
    }
    score.estimated_mos = parse_strict_double(reply.get("estimated-mos"));
    score.mos_method = reply.get("mos-method");
    score.mos_version = reply.get("mos-version");
    require(score.unavailable.empty() && score.estimated_mos >= 1 && score.estimated_mos <= 5 && score.mos_method == fipc::cvqa_mos_method(height) &&
            score.mos_version != "none" && score.mos_version.size() <= 96, "invalid estimated MOS");
  }

  void summary(const Record& reply, Score& score, Plan& plan, uint64_t frames) const {
    const std::initializer_list<const char*> stats = {"rss", "allocated", "reserved"};
    const std::initializer_list<const char*> mos = {"estimated-mos", "mos-height", "mos-method", "mos-version", "mos-reason"};
    reply.check("SUMMARY", {"id", "metric", "side", "samples", "excluded", "value", "raw", "reason",
                            "minimum", "worst-index", "qcs", "qcs-reason", "lower", "upper"},
                score.windows ? stats : score.mos_height ? mos : std::initializer_list<const char*>{});
    const bool nr = score.name == cvqa;
    const auto n = score.samples.size();
    require(reply.get("metric") == score.name && reply.get("side") == (score.side.empty() ? "pair" : score.side), "wrong summary metric");
    require(n == reply.integer("samples") && score.excluded == reply.integer("excluded") &&
            n + score.excluded == (score.windows ? score.spatial_samples : nr ? frames / plan.schedule.step : frames), "wrong summary counts");
    if (n) {
      const auto minimum = std::min_element(score.samples.begin(), score.samples.end(), [](const Sample& a, const Sample& b) {
        return !a.perfect && (b.perfect || a.value < b.value);
      });
      // CAMBI is a distortion measure. The first maximum is the worst frame.
      const auto worst = score.name == cambi ? std::max_element(score.samples.begin(), score.samples.end(),
          [](const Sample& a, const Sample& b) { return a.value < b.value; }) : minimum;
      score.minimum_perfect = minimum->perfect;
      score.minimum = minimum->value;
      score.worst_index = worst->index;
      require(reply.integer("worst-index") == worst->index &&
              (minimum->perfect ? reply.get("minimum") == "inf" : parse_strict_double(reply.get("minimum")) == minimum->value),
              "wrong worst sample");
    } else {
      require(reply.get("minimum") == "none" && reply.get("worst-index") == "none", "unexpected minimum");
    }
    const auto& reason = reply.get("reason");
    if (reason != "none") {
      require(reply.get("value") == "none" && reply.get("raw") == "none", "unexpected pooled score");
      score.unavailable = reason;
      plan.partial = true;
    } else {
      require(n && (!nr || n >= 2) && (!(nr || fipc::deferred(score.name)) || !score.excluded), "incomplete pooled score");
      if (nr) score.raw = parse_strict_double(reply.get("raw"));
      else require(reply.get("raw") == "none", "unexpected raw score");
      score.perfect = score.minimum_perfect;
      if (score.perfect) require(reply.get("value") == "inf", "invalid perfect score");
      else score.value = parse_strict_double(reply.get("value"));
      if (score.name == cvvdp)
        require(score.value <= 10 && (n != 1 || score.value == score.samples.front().value), "invalid ColorVideoVDP pool");
      if (score.name == "vmaf" || score.name == cambi) {
        double sum = 0;
        for (const auto& sample : score.samples) sum += sample.value;
        require(std::abs(score.value - sum / n) < 1e-6, "inconsistent metric mean");
      }
    }
    if (score.mos_height) read_mos(reply, score);
    const auto& why = reply.get("qcs-reason");
    if (!score.supports_qcs()) {
      require(why == "not-applicable" && reply.get("qcs") == "none" && reply.get("lower") == "none" &&
              reply.get("upper") == "none", "unexpected QCS fields");
      return;
    }
    const auto custom = options_.ranges.find(score.name);
    score.bounds = custom == options_.ranges.end() ? fipc::default_bounds(score.name) : custom->second;
    require(parse_strict_double(reply.get("lower")) == score.bounds.first &&
            parse_strict_double(reply.get("upper")) == score.bounds.second, "wrong QCS range");
    if (why == "none") {
      require(options_.qcs && n >= 2 && score.unavailable.empty(), "unexpected QCS");
      score.qcs = parse_strict_double(reply.get("qcs"));
      require(score.qcs >= 0 && score.qcs <= 100, "invalid QCS");
    } else {
      require(reply.get("qcs") == "none" && options_.qcs == (why != "disabled"), "inconsistent QCS status");
      score.qcs_unavailable = why;
    }
  }

  static void memory(const Record& reply, ModelInfo& model) {
    model.rss = reply.integer("rss");
    model.allocated = reply.integer("allocated");
    model.reserved = reply.integer("reserved");
    require(model.allocated <= model.reserved, "invalid learned memory statistics");
  }

  void loaded(const Record& reply, ModelInfo& model, const std::string& metric = cvqa) const {
    const auto* asset = metric == simple ? "backbone" : metric == chip ? "scaler" : "profile";
    if (metric == cvvdp) {
      reply.check("CVVDP", {"id", "display", "device", "warm", "fallback", "revision", "rss", "allocated", "reserved"});
    } else {
      reply.check("LOADED", {"id", "metric", "device", "warm", "fallback", "revision", "checkpoint", asset,
                             "rss", "allocated", "reserved"});
      require(reply.get("metric") == metric, "unexpected model name");
      model.checkpoint = reply.get("checkpoint");
      model.profile = reply.get(asset);
    }
    require(contains(advertised_, metric) && model.device.empty(), "unexpected loaded model");
    const auto& device = reply.get("device");
    if (metric == chip) require(device == "cpu", "HDR-ChipQA requires CPU");
    else require(contains({"cpu", "cuda", "mps"}, device) && (options_.device == "auto" || options_.device == device ||
            (options_.device == "gpu" && device != "cpu")), "unexpected learned device");
    require(reply.get("warm") == "yes" || reply.get("warm") == "no", "invalid model state");
    for (const auto* key : {"revision", "checkpoint", asset}) {
      if (metric == cvvdp && std::string(key) != "revision") continue;
      const auto& hash = reply.get(key);
      require(hash.size() == (std::string(key) == "revision" ? 40 : 64) &&
              hash.find_first_not_of("0123456789abcdef") == std::string::npos, "invalid model identifier");
    }
    model.device = device;
    model.warm = reply.get("warm") == "yes";
    model.fallback = reply.get("fallback");
    model.revision = reply.get("revision");
    memory(reply, model);
  }

  void validate_size(fipc::Rect r, bool wide) const {
    require(r.fits() && static_cast<uint64_t>(std::max(r.w, r.h)) <= max_side_ &&
            r.pixels() <= max_pixels_ && r.pixels() * (wide ? 6 : 3) <= max_bytes_, "picture exceeds worker limits");
  }

  void validate_picture(const fipc::Picture& p, bool wide) const {
    require(contains(transfers_, p.hdr() ? p.transfer : "sdr"), "worker lacks required transfer");
    require(p.unsupported(wide ? 16 : 8).empty(), "worker accepted an unsupported picture");
  }

  void vmaf_info(const Record& reply, Result& result, bool wide) {
    reply.check("VMAF", {"id", "model", "sha256", "libvmaf", "commit", "zimg", "fps-num", "fps-den",
                         "depth", "chroma", "color-ref", "color-dist"});
    auto& m = result.vmaf;
    const auto& rate = result.context.rate;
    const auto& roi = result.context.region;
    require(m.model.empty() && vmaf_geometry(roi.w, roi.h), "unexpected VMAF geometry or duplicate model");
    require(rate.num && rate.den && rate.num == reply.integer("fps-num", INT32_MAX) &&
            rate.den == reply.integer("fps-den", INT32_MAX), "wrong VMAF cadence");
    const bool hdr = result.left.hdr();
    const auto color = hdr ? "limited:bt2020:pq:bt2020nc" : "unset";
    std::string expected = hdr ? "hdr_vmaf_v1.1.8" : "vmaf_v1.0.16";
    if (rate.num > 30 * rate.den) expected += "_hfr";
    const auto& distance = options_.vmaf_distance;
    const bool uhd = roi.h == 2160;
    require(distance == "auto" || distance == "3h" || distance == (uhd ? "1.5h" : "5h"), "invalid VMAF distance");
    if (uhd) expected += distance == "3h" ? "_3d0h_2160" : "_1d5h_2160";
    else expected += distance == "5h" ? "_5d0h" : "_3d0h";
    m = {reply.get("model"), reply.get("sha256"), reply.get("libvmaf"), reply.get("commit"),
         reply.get("zimg"), reply.get("color-ref"), reply.get("color-dist"), int(reply.integer("depth", 16))};
    require(m.model == expected && m.sha256.size() == 64 &&
            m.sha256.find_first_not_of("0123456789abcdef") == std::string::npos, "wrong VMAF model");
    require(m.color_ref == color && m.color_dist == color && m.depth == (wide ? 10 : 8) &&
            reply.get("chroma") == "420", "wrong VMAF input representation");
  }

  bool negotiate(const std::string& id, Result& result, Plan& plan, fipc::Rect roi, bool wide) {
    auto deadline = Clock::now() + (plan.loads_model() ? timeouts_.load : timeouts_.transfer);
    for (;;) {
      const auto reply = read(id, deadline);
      if (reply.op == "SKIP") {
        Score skipped;
        skipped.name = reply.get("metric");
        if (metrics::is_no_reference(skipped.name) && !contains(plan.native, skipped.name)) {
          reply.check("SKIP", {"id", "metric", "side", "reason"});
          skipped.side = reply.get("side");
          skipped.windows = skipped.name == simple && plan.trace_simple;
          deadline = Clock::now() + timeouts_.load;
          consume(plan.selected_sides(skipped.name), skipped.side);
        } else {
          reply.check("SKIP", {"id", "metric", "reason"});
          consume(plan.native, skipped.name);
        }
        skipped.unavailable = reply.get("reason");
        result.scores.push_back(std::move(skipped));
        plan.partial = true;
        continue;
      }
      if (reply.op == "CAMBI") {
        reply.check("CAMBI", {"id", "libvmaf", "commit", "zimg", "depth"});
        require(!plan.cambi_sides.empty() && result.cambi.version.empty() && reply.integer("depth") == (wide ? 10u : 8u),
                "unexpected CAMBI input or duplicate metadata");
        result.cambi = {reply.get("libvmaf"), reply.get("commit"), reply.get("zimg"), wide ? 10 : 8};
        continue;
      }
      if (reply.op == "VMAF") {
        require(plan.deferred && contains(plan.native, "vmaf"), "unsolicited VMAF model");
        vmaf_info(reply, result, wide);
        continue;
      }
      if (reply.op == "CVVDP") {
        require(plan.perceptual && contains(plan.native, cvvdp), "unsolicited ColorVideoVDP model");
        loaded(reply, result.cvvdp_model, cvvdp);
        result.cvvdp_display = reply.get("display");
        require(result.cvvdp_display == fipc::cvvdp_display(result.left, result.right, options_.cvvdp_display),
                "wrong ColorVideoVDP display");
        deadline = Clock::now() + timeouts_.load;
        continue;
      }
      if (reply.op == "LOADED") {
        const auto& metric = reply.get("metric");
        require(metric != cambi && !plan.selected_sides(metric).empty(), "unsolicited model load");
        loaded(reply, metric == chip ? result.chip_model : metric == simple ? result.simple_model : result.model, metric);
        deadline = Clock::now() + timeouts_.load;
        continue;
      }
      require(result.vmaf.model.empty() || contains(plan.native, "vmaf"), "skipped VMAF after model selection");
      require(result.cvvdp_display.empty() || contains(plan.native, cvvdp), "skipped ColorVideoVDP after model selection");
      require(plan.cambi_sides.empty() == result.cambi.version.empty(), "unexpected CAMBI plan");
      require(plan.chip_sides.empty() == result.chip_model.device.empty(), "unexpected HDR-ChipQA plan");
      if (plan.empty()) {
        require(result.model.device.empty() && result.simple_model.device.empty(), "loaded a skipped metric");
        done(reply, "0", "0", "unavailable");
        return false;
      }
      const std::initializer_list<const char*> extra = {"nr-sides", "left-region", "right-region"};
      const std::initializer_list<const char*> seq_extra = {"nr-sides", "left-region", "right-region", "cvqa-step"};
      const std::initializer_list<const char*> simple_extra = {"nr-sides", "left-region", "right-region", "cvqa-step", "simple-sides"};
      const std::initializer_list<const char*> trace_extra = {
          "nr-sides", "left-region", "right-region", "cvqa-step", "simple-sides", "simple-step"};
      auto envelope = reply;
      if (plan.cambi_requested) {
        require(reply.get("cambi-sides") == Plan::side_list(plan.cambi_sides), "wrong CAMBI sides");
        envelope.fields.erase("cambi-sides");
      }
      if (plan.chip_requested) {
        require(reply.get("chip-sides") == Plan::side_list(plan.chip_sides), "wrong HDR-ChipQA sides");
        envelope.fields.erase("chip-sides");
      }
      envelope.check("ACCEPT", {"id", "metrics", "device"}, plan.trace_simple ? trace_extra : plan.simple_requested ? simple_extra :
                  plan.sequence ? seq_extra : plan.nr ? extra : std::initializer_list<const char*>{});
      auto accepted = plan.native;
      if (!plan.cambi_sides.empty()) accepted.push_back(cambi);
      if (!plan.sides.empty()) accepted.push_back(cvqa);
      if (!plan.simple_sides.empty()) accepted.push_back(simple);
      if (!plan.chip_sides.empty()) accepted.push_back(chip);
      require(reply.get("metrics") == fipc::join(accepted), "wrong accepted metrics");
      const auto& limits = wide ? min_side48_ : min_side_;
      for (const auto& metric : plan.native) {
        require(contains(advertised_, metric), "unadvertised metric");
        require(fipc::domain_error(result.left, result.right, metric).empty(), "worker accepted an incompatible sample domain");
        const bool even = (roi.w % 2 == 0 && roi.h % 2 == 0);
        require(!roi.empty() && (wide || even || metric == cvvdp), "worker accepted an invalid region");
        if (metric == "vmaf") {
          require(plan.deferred && !result.vmaf.model.empty(), "missing VMAF model");
        } else if (metric == cvvdp) {
          require(plan.deferred && !result.cvvdp_display.empty() && std::min(roi.w, roi.h) >= 16 &&
                  (!plan.sequence || result.context.rate.num), "invalid ColorVideoVDP plan");
        } else if (metric == "xpsnr") {
          const auto& rate = result.context.rate;
          require(plan.deferred && plan.sequence && rate.num >= rate.den && (even || roi.pixels() <= 2048*1152),
                  "invalid XPSNR plan");
        } else {
          require(limits.count(metric) && static_cast<uint64_t>(std::min(roi.w, roi.h)) >= limits.at(metric),
                  "unsupported metric or invalid region");
        }
      }
      if (!plan.native.empty() || !plan.cambi_sides.empty()) {
        result.device = reply.get("device");
        const bool vmaf_only = plan.native.size() == 1 && plan.native.front() == "vmaf";
        require(result.device == "cpu" && (plan.nr || plan.perceptual || vmaf_only || options_.device == "auto" || options_.device == "cpu"),
                "unexpected worker device");
      } else {
        require(reply.get("device") == "none", "unexpected native device");
      }
      if (plan.sequence) {
        if (options_.qcs) {
          for (const auto& name : accepted) require(name == simple || name == chip || name == cambi || contains(qcs_, name), "worker lacks requested QCS capability");
        }
        if (!plan.sides.empty()) {
          plan.schedule.step = result.context.rate.interval(options_.cvqa_interval);
          require(plan.schedule.step && plan.schedule.step <= max_frames_ / 2, "invalid sample interval");
        }
        require(reply.integer("cvqa-step") == plan.schedule.step, "wrong sample interval");
      }
      if (plan.simple_requested) {
        const auto step = result.simple.step;
        if (plan.trace_simple) {
          require(reply.integer("simple-step") == (plan.simple_sides.empty() ? 0 : step), "wrong SimpleVQA step");
        }
        require(reply.get("simple-sides") == Plan::side_list(plan.simple_sides) &&
                plan.simple_sides.empty() == result.simple_model.device.empty() &&
                (plan.simple_sides.empty() || (step && step <= max_frames_ / result.simple.minimum())), "unexpected SimpleVQA plan");
      }
      if (plan.nr || plan.sequence) {
        require(reply.get("nr-sides") == Plan::side_list(plan.sides) && plan.sides.empty() == result.model.device.empty(),
                "unexpected learned metric plan");
      }
      // Reconstruct both payloads from our snapshot. Never accept a worker's
      // request for extra pixels, pitch padding or an unselected side.
      auto region = [&](const fipc::Picture& p, const std::string& side) {
        auto rect = plan.native.empty() ? fipc::Rect{} : roi;
        if (contains(plan.simple_sides, side)) require(!p.hdr(), "SimpleVQA requires SDR");
        if (contains(plan.cambi_sides, side)) require(fipc::cambi_error(p).empty(), "invalid CAMBI input");
        if (contains(plan.chip_sides, side))
          require(std::min(p.nr.w, p.nr.h) >= 52 && !((p.nr.w | p.nr.h) & 1) && (p.hdr() || p.primaries == "bt709"),
                  "invalid HDR-ChipQA input");
        if (contains(plan.sides, side) || plan.every_frame(side)) {
          require(fipc::nr_error(p, wide ? 16 : 8, rect).empty(), "invalid no-reference region or transfer");
          rect = rect.joined(p.nr);
        }
        if (!rect.empty()) {
          validate_picture(p, wide);
          validate_size(rect, wide);
          require(p.active.contains(rect), "payload includes padding");
        }
        if (plan.nr || plan.sequence) require(reply.get(side + "-region") == rect.str(), "incorrect payload region");
        return rect;
      };
      plan.left = region(result.left, "left");
      plan.right = region(result.right, "right");
      return true;
    }
  }

  static void native_score(const Record& reply, Score& score, std::string& clamp, const Result& result) {
    if (reply.op == "ERROR") {
      reply.check("ERROR", {"id", "index", "metric", "reason"});
      score.unavailable = reply.get("reason");
      return;
    }
    if (fipc::pu21(score.name)) {
      reply.check("SCORE", {"id", "index", "metric", "value", "clamp"});
      score.clamp = reply.get("clamp");
      require(contains({"none", "left", "right", "both"}, score.clamp), "invalid PU21 clamp status");
      require(clamp.empty() || clamp == score.clamp, "inconsistent PU21 clamp status");
      clamp = score.clamp;
    } else {
      reply.check("SCORE", {"id", "index", "metric", "value"});
    }
    const auto& value = reply.get("value");
    score.perfect = (score.name == "psnr" || score.name == "pu21-psnr" || score.name == "xpsnr") && value == "inf";
    if (!score.perfect) {
      score.value = parse_strict_double(value);
      // PU21 has nominal peak 256 and can have negative PSNR on bright HDR.
      if (score.name == "psnr") require(score.value >= 0, "invalid PSNR");
      else if (score.name == cvvdp) require(score.value <= 10, "invalid ColorVideoVDP JOD");
      else if (score.name == "vmaf") {
        const double ceiling = result.vmaf.model.find("_3d0h_2160") == std::string::npos ? 100 : 110;
        require(score.value >= 0 && score.value <= ceiling, "invalid VMAF");
      } else if (score.name != "pu21-psnr" && score.name != "xpsnr") {
        require(score.value >= -1.00001 && score.value <= 1.00001, "invalid similarity");
      }
    }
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
    if (roi.empty()) return;
    const size_t bytes = frame.format == AV_PIX_FMT_RGB24 ? 3 : 6;
    const size_t row = static_cast<size_t>(roi.w) * bytes;
    const size_t pitch = frame.linesize[0];
    const auto* start = frame.data[0] + static_cast<size_t>(roi.y) * pitch + static_cast<size_t>(roi.x) * bytes;
    if (pitch == row) {
      pipe_.write(start, row * roi.h, timeouts_.transfer);
    } else {
      for (int y = 0; y < roi.h; ++y) pipe_.write(start + y * pitch, row, timeouts_.transfer);
    }
  }

  const metrics::Options& options_;
  const Timeouts& timeouts_;
  Process pipe_;
  std::atomic<Stage>& stage_;
  bool extended_{false}, independent_{false}, sequences_{false}, deferred_{false};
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
    return {{FrameMetadata::get_original_width(frame, frame->width), FrameMetadata::get_original_height(frame, frame->height),
             frame->sample_aspect_ratio.num, frame->sample_aspect_ratio.den,
             FrameMetadata::source_format(frame), FrameMetadata::conversion_flags(frame)}};
  }
  Timing first{}, last{};
  bool closed{false}, short_eof{false};

  bool retain(const PairView& view, const metrics::Options& options, std::string& error);
};

bool Client::Job::retain(const PairView& view, const metrics::Options& options, std::string& error) {
  const auto& context = result->context;
  const bool nr = context.mode == Mode::Frame ? options.frame_nr() : options.sequence_nr();
  const auto& roi = context.region;
  error.clear();
  const auto* left = view.left;
  const auto* right = view.right;
  const bool empty = !roi.x && !roi.y && !roi.w && !roi.h;
  if (!left || !right || left->format != right->format || left->width != right->width || left->height != right->height ||
      (!(nr && empty) && (!valid(left, roi) || !valid(right, roi))) ||
      (nr && (!valid(left, {0, 0, left->width, left->height}) || !valid(right, {0, 0, right->width, right->height})))) {
    error = "requires matching reference-counted RGB24 or RGB48LE frames and a valid region";
    return false;
  }
  if (std::max(roi.w, roi.h) > static_cast<int>(fipc::max_dimension) || static_cast<uint64_t>(roi.w) * roi.h > fipc::max_pixels) {
    error = "comparison region is too large for PixVQA";
    return false;
  }

  const bool visible = options.roi == metrics::Region::Visible;
  const auto a = describe_picture(*left, context.fit, context.left_settings, visible ? &context.left_visible : nullptr);
  const auto b = describe_picture(*right, context.fit, context.right_settings, visible ? &context.right_visible : nullptr);
  const fipc::Rect crop{roi.x, roi.y, roi.w, roi.h};
  for (const auto* side : {&a, &b}) {
    if (!empty && !side->active.contains(crop)) {
      error = "region includes canvas padding";
      return false;
    }
    if (nr) continue;  // A bad color tag need only disqualify one side.
    error = side->unsupported(left->format == AV_PIX_FMT_RGB24 ? 8 : 16);
    if (!error.empty()) {
      error = std::string(side == &a ? "reference " : "test ") + error;
      return false;
    }
  }

  const Timing t{view.pts, std::max<int64_t>(0, view.duration), view.shift, left->pts, right->pts,
                 FrameMetadata::get_filter_generation(left), FrameMetadata::get_filter_generation(right)};
  if (count >= max_sequence_pairs) {
    error = "too many pairs. Reduce duration or buffer length";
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
    auto same = [](const fipc::Picture& p, const fipc::Picture& q) {
      return p.active.str() == q.active.str() && p.nr.str() == q.nr.str() && p.transfer == q.transfer && p.color() == q.color();
    };
    if (left->width != width || left->height != height || !same(a, result->left) || !same(b, result->right) ||
        left_geometry != geometry(left) || right_geometry != geometry(right) ||
        t.left_generation != first.left_generation || t.right_generation != first.right_generation ||
        (t.pts != AV_NOPTS_VALUE && last.pts != AV_NOPTS_VALUE && t.pts < last.pts)) {
      error = "comparison changed during the sequence";
      return false;
    }
  }
  if (context.mode != Mode::Frame) {
    // Limit live retained bytes too, even if a small visible ROI is cut
    // out of a much larger canvas. One pair in flight plus two queued.
    if (context.mode == Mode::Capture) remaining_bytes = uint64_t{512} << 20;
    for (const auto* frame : {left, right}) {
      if (frame->buf[0]->size > remaining_bytes) {
        error = context.mode == Mode::Capture ? "capture pair exceeds 512 MiB. Reduce the comparison dimensions" :
                                                "snapshot exceeds memory limit. Use Alt+M to stream or reduce --frame-buffer-size";
        return false;
      }
      remaining_bytes -= frame->buf[0]->size;
    }
  }
  OwnedPair pair{Frame(av_frame_clone(left)), Frame(av_frame_clone(right)), t};
  if (!pair.left || !pair.right) {
    error = "could not retain frames";
    return false;
  }
  pending.push_back(std::move(pair));
  last = t;
  ++count;
  return true;
}

Client::Client(metrics::Options options, Timeouts timeouts, ModelEligibility eligible)
    : options_(std::move(options)), timeouts_(timeouts), thread_([this, eligible] {
        run(eligible);
        // std::thread has no SDL thread trampoline to release the error buffer.
        SDL_CleanupTLS();
      }) {}

Client::~Client() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
    interrupt_ = true;
  }
  wake_.notify_one();
  thread_.join();
}

const char* Score::kind(Mode mode) const {
  if (pooled_only()) return "pooled-only";
  if (name == "simplevqa") return "window";
  if (name == "cvvdp" && mode != Mode::Frame) return "jod-equivalent";
  if (mode != Mode::Frame) return name == "cvqa-hdr-nr" ? "sampled" : "per-frame";
  return name == "cvqa-hdr-nr" || name == "vmaf" ? "single-frame-estimate" : "frame";
}

const char* Score::pooling() const {
  if (name == "cvqa-hdr-nr") return "calibrated-raw-mean";
  if (name == "simplevqa") return windows ? "mean-fp32" : "sequence-regression";
  if (name == "cvvdp") return "cvvdp-jod";
  if (name == "hdr-chipqa") return "sequence-regression";
  if (name == "psnr" || name == "pu21-psnr") return "mean-mse";
  if (name == "xpsnr") return "pooled-distortion";
  return "mean";
}

const char* Result::status() const {
  if (!error.empty()) return "failed";
  bool usable = false, partial = short_eof;
  for (const auto& score : scores) {
    usable |= score.unavailable.empty() || !score.samples.empty();
    partial |= !score.unavailable.empty() || score.excluded != 0 ||
               (!score.qcs_unavailable.empty() && score.qcs_unavailable != "disabled" &&
                !(score.windows && score.qcs_unavailable == "need-two-samples" && score.samples.size() == 1));
  }
  return !usable ? "unavailable" : partial ? "partial" : "complete";
}

bool Client::cancel() {
  std::lock_guard<std::mutex> lock(mutex_);
  // Once a report has been sealed, poll the result. A late keypress must
  // never announce cancellation after we have published a file.
  if (!busy_ || completed_ || stage_ == Stage::Publishing) return false;
  cancelled_ = true;
  // A paused capture is between records, so CANCEL can preserve a warm
  // worker. In the middle of I/O, interrupt the transfer and discard it.
  if (!waiting_) interrupt_ = true;
  wake_.notify_one();
  return true;
}

bool Client::submit(const AVFrame* left, const AVFrame* right, FrameContext context, std::string& error) {
  const auto* clock = context.swapped ? right : left;
  return submit({left, right, clock ? clock->pts : AV_NOPTS_VALUE, context.duration_us, 0}, context, error);
}

bool Client::submit(const PairView& pair, FrameContext context, std::string& error) {
  context.mode = Mode::Frame;
  return start({pair}, context, error);
}

bool Client::sequence(const std::vector<PairView>& pairs, FrameContext context, std::string& error) {
  if (pairs.empty() || context.mode == Mode::Frame || (context.mode == Mode::Capture && pairs.size() != 1)) {
    error = "expected a synchronized buffer or one capture start pair";
    return false;
  }
  return start(pairs, context, error);
}

bool Client::start(const std::vector<PairView>& pairs, FrameContext context, std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (busy_) {
    error = "previous request is still pending";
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
    if (!next->retain(pair, options_, error)) return false;
  }
  next->result->id = next_id_++;
  interrupt_ = cancelled_ = false;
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

bool Client::append(const PairView& pair, std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!job_ || job_->closed || cancelled_ || job_->pending.size() >= 2) {
    error = "capture cannot accept a pair";
    return false;
  }
  if (!job_->retain(pair, options_, error)) return false;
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
  if (!completed_) return false;
  result = std::move(*completed_);
  completed_.reset();
  busy_ = false;
  return true;
}

void Client::run(ModelEligibility eligible) {
  Session session(options_, timeouts_, interrupt_, stage_);
  bool preloading = options_.preload;
  for (;;) {
    Job* job = nullptr;
    OwnedPair first;
    uint64_t count = 0;
    if (!preloading) {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [&] { return stop_ || job_; });
      if (stop_) return;
      job = job_.get();
      first = std::move(job->pending.front());
      job->pending.pop_front();
      if (job->result->context.mode != Mode::Capture) count = job->count;
    }
    const auto next = [&](OwnedPair& pair) {
      std::unique_lock<std::mutex> lock(mutex_);
      waiting_ = true;
      wake_.wait(lock, [&] { return stop_ || cancelled_ || job->closed || !job->pending.empty(); });
      waiting_ = false;
      if (stop_ || cancelled_) return Next::Cancel;
      if (job->pending.empty()) return Next::End;
      pair = std::move(job->pending.front());
      job->pending.pop_front();
      return Next::Pair;
    };
    auto preload = preloading ? std::make_unique<Result>() : nullptr;
    auto& result = preloading ? *preload : *job->result;
    try {
      stage_ = Stage::Connecting;
      session.connect(result);
      if (preloading) session.preload(result, eligible);
      else {
        session.score(result, std::move(first), count, next, processed_);
        if (result.context.mode != Mode::Capture && result.timeline.empty()) {
          // A short or unsupported snapshot can be rejected before ACCEPT.
          result.timeline.push_back(job->first);
          for (const auto& pair : job->pending) result.timeline.push_back(pair.timing);
          result.span_us = span(job->first, job->last);
        }
      }
    } catch (const std::exception& e) {
      result.error = e.what();
      result.scores.clear();
      session.invalidate();
    }
    // Release retained pictures before exporting. All writes stay off
    // the playback thread, including a potentially long sample trace.
    std::unique_ptr<Job> retired;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_) return;
      if (preloading) {
        preload_ = std::move(preload);
        preloading = false;
        stage_ = Stage::Idle;
        continue;
      }
      if (cancelled_) interrupt_ = true;
      result.short_eof = job->short_eof;
      result.submitted = job->count;
      result.processed = processed_;
      retired = std::move(job_);
    }
    retired->pending.clear();
    first = {};
    if (options_.export_format != metrics::Export::Off && !interrupt_) {
      stage_ = Stage::Exporting;
      const auto seal = [&] {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_ || cancelled_) return false;
        stage_ = Stage::Publishing;
        return true;
      };
      try {
        metrics::write_export(result, options_, interrupt_, seal);
      } catch (const std::exception& e) {
        result.export_error = e.what();  // A disk failure must preserve the scores.
      }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_) return;
    if (cancelled_) {
      result.scores.clear();
      result.error = "cancelled";
    }
    completed_ = std::move(retired->result);
    stage_ = Stage::Idle;
  }
}

}  // namespace pixvqa_ipc
