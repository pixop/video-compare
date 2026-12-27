#include "pixvqa_client.h"

#include <algorithm>
#include <map>
#include <utility>
extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
}
#include "frame_metadata.h"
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

struct FrameDeleter {
  void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using Frame = std::unique_ptr<AVFrame, FrameDeleter>;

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
  Session(const metrics::Options& options, const Timeouts& timeouts, const std::atomic<bool>& interrupt)
      : options_(options), timeouts_(timeouts), pipe_(interrupt) {}

  void connect(Result& result) {
    if (!pipe_.running()) {
      const auto path = pipe_.open(options_.executable);
      const auto hello = fipc::parse(pipe_.line(Clock::now() + timeouts_.startup));
      const std::initializer_list<const char*> extra = {
          "max-pixels", "alignment48", "min48-psnr", "min48-ssim", "min48-msssim"};
      const auto minor = hello.integer("minor", 2);
      extended_ = minor >= 1;
      independent_ = minor >= 2;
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
      worker_ = path + " " + hello.get("version") + " (" + hello.get("build") + "), formats=" + hello.get("formats") +
                ", metrics=" + hello.get("metrics") + ", native-devices=" + hello.get("devices") +
                ", configured-models=" + hello.get("models");
    }
    result.worker = worker_;
  }

  void preload(Result& result) {
    if (!independent_ || !options_.frame_nr()) return;
    pipe_.send(fipc::encode("PRELOAD", {{"id", "0"}, {"metric", cvqa}, {"device", options_.device},
                                        {"threads", to_string(options_.threads)}}), Clock::now() + timeouts_.transfer);
    const auto reply = read("0", Clock::now() + timeouts_.load);
    if (reply.op == "SKIP") {
      reply.check("SKIP", {"id", "metric", "reason"});
      require(reply.get("metric") == cvqa, "wrong preload metric");
      result.model.unavailable = reply.get("reason");
    } else {
      loaded(reply, result.model);
    }
  }

  void score(const AVFrame& left, const AVFrame& right, Result& result) {
    const auto& ctx = result.context;
    const auto& a = result.left;
    const auto& b = result.right;
    const fipc::Rect roi{ctx.region.x, ctx.region.y, ctx.region.w, ctx.region.h};
    const bool wide = left.format == AV_PIX_FMT_RGB48LE;
    const auto selection = options_.expand(a.hdr() || b.hdr(), false);
    const bool nr = independent_ && contains(selection, cvqa);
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
        {"id", id}, {"mode", "frame"}, {"count", "1"}, {"metrics", fipc::join(selection)},
        {"device", options_.device}, {"threads", to_string(options_.threads)},
        {"width", to_string(roi.w)}, {"height", to_string(roi.h)}, {"format", wide ? "rgb48le" : "rgb24"},
        {"left", ctx.swapped ? rendition : "left"}, {"right", ctx.swapped ? "left" : rendition},
        {"left-trc", extended_ ? a.transfer : "sdr"}, {"right-trc", extended_ ? b.transfer : "sdr"},
        {"reference", "left"}, {"timebase", "1:1000000"}, {"fps-num", "0"}, {"fps-den", "1"}, {"fps-confidence", "unknown"}};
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
    if (nr) {
      consume(plan.native, cvqa);
      if (options_.nr_sides != metrics::Sides::Right) plan.sides.push_back("left");
      if (options_.nr_sides != metrics::Sides::Left) plan.sides.push_back("right");
      fields.emplace_back("nr-sides", plan.side_list());
    }
    pipe_.send(fipc::encode("BEGIN", fields), Clock::now() + timeouts_.transfer);
    if (!negotiate(id, result, plan, roi, wide)) return;

    const auto comparison_pts = ctx.swapped ? pts(right) : pts(left);
    pipe_.send(fipc::encode("FRAME", {{"id", id}, {"index", "0"}, {"pts", comparison_pts},
                                      {"duration", to_string(std::max<int64_t>(0, ctx.duration_us))},
                                      {"left-pts", pts(left)}, {"right-pts", pts(right)}, {"left-key", result.left_key}, {"right-key", result.right_key},
                                      {"left-bytes", to_string(plan.left.pixels() * (wide ? 6 : 3))},
                                      {"right-bytes", to_string(plan.right.pixels() * (wide ? 6 : 3))}}),
               Clock::now() + timeouts_.transfer);
    send_picture(left, plan.left);
    send_picture(right, plan.right);

    const auto deadline = Clock::now() + (plan.sides.empty() ? timeouts_.scoring : timeouts_.inference);
    std::string clamp;
    while (!plan.empty()) {
      const auto reply = read(id, deadline);
      require(reply.integer("index") == 0, "wrong sample index");
      Score score;
      score.name = reply.get("metric");
      if (nr && score.name == cvqa) {
        score.side = reply.get("side");
        consume(plan.sides, score.side);
        if (reply.op == "ERROR") {
          reply.check("ERROR", {"id", "index", "metric", "side", "reason"});
          score.unavailable = reply.get("reason");
        } else {
          reply.check("SCORE", {"id", "index", "metric", "side", "kind", "source", "effective",
                                "raw", "value", "rss", "allocated", "reserved"});
          const auto& p = score.side == "left" ? a : b;
          score.effective = reply.get("effective");
          require(reply.get("kind") == "single-frame" && reply.get("source") == p.transfer &&
                  score.effective == fipc::effective_transfer(p), "wrong estimate type or transfer");
          score.raw = parse_strict_double(reply.get("raw"));
          score.value = parse_strict_double(reply.get("value"));
          memory(reply, result.model);
        }
      } else {
        consume(plan.native, score.name);
        native_score(reply, score, clamp);
      }
      if (!score.unavailable.empty()) plan.partial = true;
      result.scores.push_back(std::move(score));
    }
    const auto ack = read(id, deadline);
    ack.check("ACK", {"id", "index"});
    require(ack.integer("index") == 0, "wrong acknowledgement");
    const auto finish = Clock::now() + timeouts_.transfer;
    pipe_.send(fipc::encode("END", {{"id", id}, {"count", "1"}}), finish);
    const auto span = comparison_pts != "unknown" && ctx.duration_us > 0 ? to_string(ctx.duration_us) : "unknown";
    done(read(id, finish), "1", span, plan.partial ? "partial" : "ok");
  }

  void invalidate() { pipe_.close(false); }

 private:
  struct Plan {
    bool nr{false}, partial{false};
    std::vector<std::string> native, sides;
    fipc::Rect left, right;
    bool empty() const { return native.empty() && sides.empty(); }
    std::string side_list() const { return sides.empty() ? "none" : sides.size() == 2 ? "both" : sides.front(); }
  };

  static void memory(const Record& reply, ModelInfo& model) {
    model.rss = reply.integer("rss");
    model.allocated = reply.integer("allocated");
    model.reserved = reply.integer("reserved");
    require(model.allocated <= model.reserved, "invalid learned memory statistics");
  }

  void loaded(const Record& reply, ModelInfo& model) const {
    reply.check("LOADED", {"id", "metric", "device", "warm", "fallback", "revision", "checkpoint", "profile",
                           "rss", "allocated", "reserved"});
    require(reply.get("metric") == cvqa && contains(advertised_, cvqa) && model.device.empty(), "unexpected loaded model");
    const auto& device = reply.get("device");
    require(contains({"cpu", "cuda", "mps"}, device) && (options_.device == "auto" || options_.device == device ||
            (options_.device == "gpu" && device != "cpu")), "unexpected learned device");
    require(reply.get("warm") == "yes" || reply.get("warm") == "no", "invalid model state");
    for (const auto* key : {"revision", "checkpoint", "profile"}) {
      const auto& hash = reply.get(key);
      require(hash.size() == (std::string(key) == "revision" ? 40 : 64) &&
              hash.find_first_not_of("0123456789abcdef") == std::string::npos, "invalid model identifier");
    }
    model.device = device;
    model.warm = reply.get("warm") == "yes";
    model.fallback = reply.get("fallback");
    model.revision = reply.get("revision");
    model.checkpoint = reply.get("checkpoint");
    model.profile = reply.get("profile");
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

  bool negotiate(const std::string& id, Result& result, Plan& plan, fipc::Rect roi, bool wide) {
    auto deadline = Clock::now() + (plan.nr ? timeouts_.load : timeouts_.transfer);
    for (;;) {
      const auto reply = read(id, deadline);
      if (reply.op == "SKIP") {
        Score skipped;
        skipped.name = reply.get("metric");
        if (plan.nr && skipped.name == cvqa) {
          reply.check("SKIP", {"id", "metric", "side", "reason"});
          skipped.side = reply.get("side");
          consume(plan.sides, skipped.side);
        } else {
          reply.check("SKIP", {"id", "metric", "reason"});
          consume(plan.native, skipped.name);
        }
        skipped.unavailable = reply.get("reason");
        result.scores.push_back(std::move(skipped));
        plan.partial = true;
        continue;
      }
      if (reply.op == "LOADED") {
        require(!plan.sides.empty(), "unsolicited model load");
        loaded(reply, result.model);
        deadline = Clock::now() + timeouts_.transfer;
        continue;
      }
      if (plan.empty()) {
        require(result.model.device.empty(), "loaded a skipped metric");
        done(reply, "0", "0", "unavailable");
        return false;
      }
      const std::initializer_list<const char*> extra = {"nr-sides", "left-region", "right-region"};
      reply.check("ACCEPT", {"id", "metrics", "device"}, plan.nr ? extra : std::initializer_list<const char*>{});
      auto accepted = plan.native;
      if (!plan.sides.empty()) accepted.push_back(cvqa);
      require(reply.get("metrics") == fipc::join(accepted), "wrong accepted metrics");
      const auto& limits = wide ? min_side48_ : min_side_;
      for (const auto& metric : plan.native) {
        require(contains(advertised_, metric) && limits.count(metric), "unadvertised or unsupported metric");
        require(fipc::domain_error(result.left, result.right, metric).empty(), "worker accepted an incompatible sample domain");
        require(!roi.empty() && (wide || (roi.w % 2 == 0 && roi.h % 2 == 0)) &&
                static_cast<uint64_t>(std::min(roi.w, roi.h)) >= limits.at(metric), "worker accepted an invalid region");
      }
      if (!plan.native.empty()) {
        result.device = reply.get("device");
        require(result.device == "cpu" && (plan.nr || options_.device == "auto" || options_.device == "cpu"),
                "unexpected worker device");
      } else {
        require(reply.get("device") == "none", "unexpected native device");
      }
      if (plan.nr) {
        require(reply.get("nr-sides") == plan.side_list() && plan.sides.empty() == result.model.device.empty(),
                "unexpected learned metric plan");
      }
      // Reconstruct both payloads from our snapshot. Never accept a worker's
      // request for extra pixels, pitch padding or an unselected side.
      auto region = [&](const fipc::Picture& p, const std::string& side) {
        auto rect = plan.native.empty() ? fipc::Rect{} : roi;
        if (contains(plan.sides, side)) {
          require(fipc::nr_error(p, wide ? 16 : 8, rect).empty(), "invalid learned region or transfer");
          rect = rect.joined(p.nr);
        }
        if (!rect.empty()) {
          validate_picture(p, wide);
          validate_size(rect, wide);
          require(p.active.contains(rect), "payload includes padding");
        }
        if (plan.nr) require(reply.get(side + "-region") == rect.str(), "incorrect payload region");
        return rect;
      };
      plan.left = region(result.left, "left");
      plan.right = region(result.right, "right");
      return true;
    }
  }

  static void native_score(const Record& reply, Score& score, std::string& clamp) {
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
    score.perfect = (score.name == "psnr" || score.name == "pu21-psnr") && value == "inf";
    if (!score.perfect) {
      score.value = parse_strict_double(value);
      // PU21 has nominal peak 256 and can have negative PSNR on bright HDR.
      if (score.name == "psnr") require(score.value >= 0, "invalid PSNR");
      else if (score.name != "pu21-psnr") require(score.value >= -1.00001 && score.value <= 1.00001, "invalid similarity");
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
  bool extended_{false}, independent_{false};
  uint64_t max_side_{0}, max_bytes_{0}, max_pixels_{0};
  std::vector<std::string> advertised_, transfers_;
  std::map<std::string, uint64_t> min_side_, min_side48_;
  std::string worker_;
};

}  // namespace

struct Client::Job {
  Frame left, right;
  std::unique_ptr<Result> result;
};

Client::Client(metrics::Options options, Timeouts timeouts)
    : options_(std::move(options)), timeouts_(timeouts), thread_([this] {
        run();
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

void Client::cancel() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (busy_ && !completed_) interrupt_ = true;
}

bool Client::submit(const AVFrame* left, const AVFrame* right, FrameContext context, std::string& error) {
  const auto& roi = context.region;
  error.clear();
  const bool nr = options_.frame_nr();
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

  const bool visible = options_.roi == metrics::Region::Visible;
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

  std::lock_guard<std::mutex> lock(mutex_);
  if (busy_) {
    error = "previous request is still pending";
    return false;
  }
  auto next = std::make_unique<Job>();
  next->left.reset(av_frame_clone(left));
  next->right.reset(av_frame_clone(right));
  if (!next->left || !next->right) {
    error = "could not retain frames";
    return false;
  }
  next->result = std::make_unique<Result>();
  next->result->id = next_id_++;
  next->result->context = context;
  next->result->left = a;
  next->result->right = b;
  next->result->left_key = FrameMetadata::make_frame_key(left);
  next->result->right_key = FrameMetadata::make_frame_key(right);
  interrupt_ = false;
  job_ = std::move(next);
  busy_ = true;
  wake_.notify_one();
  return true;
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

void Client::run() {
  Session session(options_, timeouts_, interrupt_);
  bool preloading = options_.preload;
  for (;;) {
    std::unique_ptr<Job> job;
    if (!preloading) {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [&] { return stop_ || job_; });
      if (stop_) return;
      job = std::move(job_);
    }
    auto result = preloading ? std::make_unique<Result>() : std::move(job->result);
    try {
      session.connect(*result);
      if (job) session.score(*job->left, *job->right, *result);
      else session.preload(*result);
    } catch (const std::exception& e) {
      result->error = e.what();
      result->scores.clear();
      session.invalidate();
    }
    job.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_) return;
    if (preloading) {
      preload_ = std::move(result);
      preloading = false;
    } else {
      if (interrupt_) {
        result->scores.clear();
        result->error = "cancelled";
      }
      completed_ = std::move(result);
    }
  }
}

}  // namespace pixvqa_ipc
