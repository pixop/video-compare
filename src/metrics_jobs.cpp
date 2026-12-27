#include "metrics_jobs.h"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <sstream>
#include "config.h"
#include "frame_metadata.h"
#include "hdr_luminance_metrics.h"

namespace metrics {
namespace {

std::string time_text(int64_t pts) {
  return pts == INT64_MIN ? "unknown" : std::to_string(pts);
}

void describe(std::ostream& out, const fipc::Picture& p, bool verbose) {
  out << p.transfer;
  if (p.transfer == "hlg") out << "(" << p.peak << "nits,gamma=" << p.gamma << ")";
  if (p.applied_gain != 1) out << " gain=" << p.applied_gain;
  if (verbose) {
    out << " color=" << p.color() << " levels=" << p.levels()
        << " active=" << p.active.str() << " nr=" << p.nr.str();
  }
}

void describe_model(std::ostream& out, const pixvqa_ipc::ModelInfo& model, bool verbose, bool simple = false) {
  if (model.device.empty()) return;
  const char* name = simple ? "simplevqa" : "cvqa";
  out << " " << name << "-device=" << model.device;
  if (model.fallback != "none") out << " fallback=" << model.fallback;
  if (verbose) {
    out << " " << name << "-load=" << (model.warm ? "warm" : "cold") << " revision=" << model.revision
        << " checkpoint=" << model.checkpoint << (simple ? " backbone=" : " profile=") << model.profile
        << " peak-rss-bytes=" << model.rss << " peak-allocated-bytes=" << model.allocated
        << " peak-reserved-bytes=" << model.reserved;
  }
}

bool same_rate(fipc::Rate a, fipc::Rate b) {
  return a.num == b.num && a.den == b.den && a.tick_us == b.tick_us;
}

double elapsed_seconds(int64_t pts, int64_t origin) {
  return static_cast<double>(uint64_t(pts) - uint64_t(origin)) / 1000000.0;
}

bool covered(const History::Position& pos, uint64_t frames, bool regular, double duration, int64_t origin) {
  return regular ? pos.rate.seconds(frames) >= duration :
                   elapsed_seconds(pos.pts, origin) + std::max<int64_t>(0, pos.duration) / 1000000.0 >= duration;
}

void describe_sequence(std::ostream& out, const pixvqa_ipc::Result& result, const Options& options) {
  const auto& ctx = result.context;
  out << " mode=" << (ctx.mode == pixvqa_ipc::Mode::Buffer ? "buffer" : "capture")
      << " pairs=" << result.timeline.size() << " span-us=" << (result.span_us ? std::to_string(result.span_us) : "unknown");
  if (options.builtin) out << " builtin=frame-only";
  if (!options.qcs) out << " qcs=off";
  if (ctx.mode == pixvqa_ipc::Mode::Capture) {
    out << " requested-s=" << options.duration << " coverage="
        << (!result.processed ? "unavailable" : result.short_eof ? "partial-eof" : "complete");
  }
  out << " fps=";
  if (ctx.rate.num) out << ctx.rate.num << "/" << ctx.rate.den;
  else out << "unknown";
  if (!result.timeline.empty()) out << " start-us=" << time_text(result.timeline.front().pts) << " last-us=" << time_text(result.timeline.back().pts);
  if (!result.simple_sampling.empty()) {
    out << " simplevqa-sampling=" << result.simple_sampling << " window=" << fipc::simple_window;
    const auto step = result.simple.step;
    if (step) {
      out << " step=" << step << " intervals=" << result.timeline.size() / step
          << " tail-frames=" << result.timeline.size() % step;
    }
  }
  if (options.frame_nr()) {
    out << " cvqa-interval=" << options.cvqa_interval;
    const auto step = ctx.rate.interval(options.cvqa_interval);
    if (step) {
      const auto seconds = ctx.rate.seconds(step);
      out << " step=" << step << " spacing-s=" << seconds << " samples-per-s=" << 1.0 / seconds
          << " intervals=" << result.timeline.size() / step << " tail-frames=" << result.timeline.size() % step;
    }
  }
}

void describe_consistency(std::ostream& out, const pixvqa_ipc::Result& result, const pixvqa_ipc::Score& score, bool verbose) {
  if (!score.unavailable.empty() && score.qcs_unavailable.empty()) return;  // Skipped before ACCEPT.
  out << " samples=" << score.samples.size() << " excluded=" << score.excluded;
  if (!score.sample_error.empty()) out << " first-error=" << score.sample_error;
  if (!score.samples.empty()) {
    out << " min=" << (score.minimum_perfect ? "inf" : fipc::decimal(score.minimum))
        << " worst-index=" << score.worst_index << " worst-pts-us=" << time_text(result.timeline.at(score.worst_index).pts);
  }
  if (score.qcs_unavailable != "disabled") {
    if (score.qcs_unavailable.empty()) out << " QCS=" << fipc::decimal(score.qcs) << "%";
    else out << " QCS=unavailable(" << score.qcs_unavailable << ")";
    out << " bounds=" << fipc::decimal(score.bounds.first) << ":" << fipc::decimal(score.bounds.second);
  }
  if (score.windows && result.simple.fixed && score.qcs_unavailable == "need-two-samples") {
    out << " (64 frames needed for QCS)";
  }
  // Keep the summary short even for long captures. The verbose trace
  // and exports always contain the entire series with timestamps.
  if (score.windows && score.samples.size() > 1 && score.samples.size() <= 8) {
    out << " predictions=[";
    for (size_t i = 0; i < score.samples.size(); ++i) {
      const auto& sample = score.samples[i];
      if (i) out << ",";
      out << sample.index << ":" << sample.value;
    }
    out << "]";
  }
  if (!verbose) return;
  for (const auto& sample : score.samples) {
    const auto& t = result.timeline.at(sample.index);
    out << "\n    sample metric=" << score.name << " side=" << (score.side.empty() ? "pair" : score.side)
        << " index=" << sample.index << " pts-us=" << time_text(t.pts) << " duration-us=" << t.duration << " shift-us=" << t.shift
        << " left-key=" << FrameMetadata::make_frame_key(t.left_pts, t.left_generation)
        << " right-key=" << FrameMetadata::make_frame_key(t.right_pts, t.right_generation);
    if (score.name == "cvqa-hdr-nr") out << " raw=" << fipc::decimal(sample.raw);
    out << " value=" << (sample.perfect ? "inf" : fipc::decimal(sample.value));
  }
}

// Keep the full scores and protocol diagnostics in the console. The
// transient message pairs the two independent estimates in visual order.
std::string mos_lines(const pixvqa_ipc::Result& result) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(2);
  for (const auto& score : result.scores) {
    if (score.mos_method.empty()) continue;
    const bool left = score.side == "left";
    out << (left ? "\nLeft" : "\nRight") << "  CVQA est. MOS " << score.estimated_mos
        << " (" << score.mos_method << ", " << score.mos_height << "p";
    if ((left ? result.left : result.right).transfer == "hlg") out << ", HLG → PQ";
    out << ")";
    for (const auto& other : result.scores) {
      if (other.name == "simplevqa" && other.side == score.side && other.unavailable.empty()) {
        out << "  |  SimpleVQA " << other.value;
      }
    }
  }
  return out.str();
}

std::string report(const pixvqa_ipc::Result& result, const Options& options, bool verbose) {
  const bool sequence = result.context.mode != pixvqa_ipc::Mode::Frame;
  const auto& ctx = result.context;
  const auto& roi = ctx.region;
  const std::string rendition = "right-" + std::to_string(ctx.right_index + 1);
  std::ostringstream out;
  // A no-reference request uses each input's own picture. A paired ROI
  // would be misleading when zoomed, with padding or with no overlap.
  const bool nr_only = std::all_of(result.scores.begin(), result.scores.end(), [](const pixvqa_ipc::Score& score) {
    return score.name == "cvqa-hdr-nr" || score.name == "simplevqa";
  });
  out << "PixVQA #" << result.id << (nr_only ? " left=" : " reference=") << (ctx.swapped ? rendition : "left") << "[" << result.left_key << "]"
      << (nr_only ? " right=" : " test=") << (ctx.swapped ? "left" : rendition) << "[" << result.right_key << "]";
  if (!nr_only) out << " roi=" << roi.w << "x" << roi.h << "+" << roi.x << "+" << roi.y;
  out << std::setprecision(9) << (nr_only ? " left-color=" : " ref-color=");
  describe(out, result.left, verbose);
  out << (nr_only ? " right-color=" : " test-color=");
  describe(out, result.right, verbose);
  const auto& t = result.first;
  out << " status=" << result.status() << " canvas=" << result.canvas.width << "x" << result.canvas.height
      << " sources=" << result.left_source.width << "x" << result.left_source.height << "/"
      << result.right_source.width << "x" << result.right_source.height
      << " pts-us=" << time_text(t.pts) << " left-pts-us=" << time_text(t.left_pts)
      << " right-pts-us=" << time_text(t.right_pts) << " shift-us=" << t.shift;
  bool sample = false, pu = false, xpsnr = false;
  std::string clamp;
  for (const auto& score : result.scores) {
    if (!score.unavailable.empty() || !score.side.empty()) continue;
    if (fipc::pu21(score.name)) {
      pu = true;
      clamp = score.clamp;
    } else if (score.name == "xpsnr") {
      xpsnr = true;
    } else if (score.name != "vmaf") {
      sample = true;
    }
  }
  if (sample) {
    out << " converted-comparison-pixels=";
    if (result.left.rgb_depth == 8) out << "rgb24->bt709-limited-420p8";
    else out << "rgb48le->" << (result.left.hdr() ? "bt2020nc" : "bt709") << "-limited-444p16";
  }
  if (xpsnr) {
    out << " xpsnr-input=";
    if (result.left.rgb_depth == 8) out << "rgb24->bt709-limited-420p8";
    else out << "rgb48le->" << (result.left.hdr() ? "bt2020nc" : "bt709") << "-limited-444p10";
    out << " xpsnr-order=" << (ctx.rate.num / ctx.rate.den < 32 ? 1 : 2);
  }
  const auto& vmaf = result.vmaf;
  if (!vmaf.model.empty()) {
    out << " vmaf-model=" << vmaf.model << " vmaf-input=";
    if (result.left.hdr()) {
      if (result.left.transfer == "hlg" || result.right.transfer == "hlg") out << "HLG → PQ ";
      out << "bt2020nc-pq";
    } else {
      out << "bt709";
    }
    out << "-limited-420p" << vmaf.depth;
    if (!sequence) out << " fps=" << ctx.rate.num << "/" << ctx.rate.den;
    if (verbose) {
      out << " model-sha256=" << vmaf.sha256 << " libvmaf=" << vmaf.version << " commit=" << vmaf.commit
          << " zimg=" << vmaf.zimg << " color-ref=" << vmaf.color_ref << " color-dist=" << vmaf.color_dist;
    }
  }
  if (pu) {
    out << " pu21=bt2020-display-nits";
    if (clamp != "none") out << " pu21-clamped=" << clamp;
  }
  if (!result.device.empty()) out << " " << result.device;
  describe_model(out, result.model, verbose);
  describe_model(out, result.simple_model, verbose, true);
  if (sequence) describe_sequence(out, result, options);
  bool short_window = false, short_simple = false, short_fixed = false, cvqa_setup = false, simple_setup = false, full_roi = false;
  for (const auto& score : result.scores) {
    out << (sequence ? "\n  " : " ") << score.name;
    if (!score.side.empty()) out << "[" << score.side << "]";
    out << "=";
    if (!score.unavailable.empty()) {
      out << "unavailable(" << score.unavailable << ")";
      if (score.unavailable == "need-two-complete-intervals") short_window = true;
      if (score.unavailable == "need-32-frames") short_fixed = true;
      if (score.unavailable == "need-eight-spatial-samples") short_simple = true;
      if (score.unavailable == "vmaf-needs-1080p-or-2160p" && options.roi != Region::Full) {
        const auto& a = result.left.active;
        const auto& b = result.right.active;
        full_roi = pixvqa_ipc::vmaf_geometry(std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x),
                                            std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y));
      }
      if (score.unavailable == "cvqa-not-configured" || score.unavailable == "simplevqa-not-configured" ||
          score.unavailable.find("missing-") == 0 || score.unavailable == "invalid-learned-config") {
        if (score.name == "cvqa-hdr-nr") cvqa_setup = true;
        if (score.name == "simplevqa") simple_setup = true;
      }
    } else if (score.perfect) {
      out << "inf";
    } else {
      if (sequence) out << fipc::decimal(score.value);
      else out << score.value;
      if (!sequence && score.name == "vmaf") out << " (single-frame estimate)";
      if (!score.mos_method.empty()) {
        out << " estimated-mos=" << fipc::decimal(score.estimated_mos) << " (" << score.mos_method << ", " << score.mos_height << "p)";
        if (verbose) out << " mos-version=" << score.mos_version;
      } else if (!score.mos_unavailable.empty()) {
        out << " estimated-mos=unavailable(" << score.mos_unavailable << ")";
      }
      if (!score.side.empty()) {
        const auto& picture = score.side == "left" ? result.left : result.right;
        out << (sequence ? " (pooled, " : " (single-frame estimate, ");
        if (picture.transfer == "hlg") out << "HLG → PQ, " << picture.peak << " nits";
        else out << (score.effective == "pq" ? "PQ" : "SDR");
        if (!verbose || picture.nr.str() != picture.active.str()) out << ", crop=" << picture.nr.str();
        if (score.name == "simplevqa") {
          out << ", spatial-samples=" << score.spatial_samples;
          if (score.windows && result.simple.fixed && score.spatial_samples == 1) out << ", single window";
        } else if (verbose) {
          out << ", raw=" << fipc::decimal(score.raw) << ", effective=" << score.effective;
        }
        out << ")";
      }
    }
    if (sequence && (score.name != "simplevqa" || score.windows) && (score.unavailable.empty() || !score.qcs_unavailable.empty())) {
      out << " basis=" << score.kind(ctx.mode) << " pooling=" << score.pooling();
      describe_consistency(out, result, score, verbose);
    }
  }
  if (full_roi) out << "\n  VMAF requires an exact 1920x1080 or 3840x2160 crop. Try --metrics-options roi=full.";
  if (short_fixed) out << "\n  SimpleVQA needs 32 consecutive SDR frames. For QCS use at least 64.";
  if (result.simple_sampling == "legacy") out << "\n  This PixVQA worker supports only native, pooled SimpleVQA. Update it for 32-frame windows and QCS.";
  if (short_simple && ctx.rate.interval(1)) {
    const auto step = ctx.rate.interval(1);
    out << "\n  SimpleVQA has " << result.timeline.size()/step << " of 8 complete spatial samples ("
        << ctx.rate.seconds(result.timeline.size()) << " s available, " << ctx.rate.seconds(8*step)
        << " s required). Try a longer Alt+M capture.";
  }
  if (short_window) out << "\n  Need two complete CVQA intervals. Use a longer Alt+M capture or decrease cvqa-interval.";
  if (cvqa_setup) out << " Check PixVQA's [cvqa-hdr-nr] setup in PIXVQA_LEARNED_CONFIG.";
  if (simple_setup) out << " Check PixVQA's [simplevqa] setup in PIXVQA_LEARNED_CONFIG.";
  return out.str();
}

}  // namespace

Jobs::Jobs(const VideoCompareConfig& config, Display& display) : config_(config), display_(display) {
  if (!config.metrics.external()) return;
  if (config.verbose) {
    std::cout << "PixVQA requested";
    for (const auto& name : config.metrics.selections) std::cout << " " << name;
    std::cout << ", device=" << config.metrics.device << ", threads=" << config.metrics.threads << std::endl;
  }
  preload_pending_ = config.metrics.preload;
}

void Jobs::report_problem(const std::string& reason) {
  std::cerr << "PixVQA: " << reason << std::endl;
  display_.set_pending_message("PixVQA: " + reason);
}

void Jobs::start_client(const AVFrame* left, const AVFrame* right) {
  preload_pending_ = false;
  try {
    const auto& options = config_.metrics;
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
    client_ = std::make_unique<pixvqa_ipc::Client>(options, pixvqa_ipc::Timeouts{}, eligible);
    preloading_ = options.preload;
    if (preloading_) progress("preparing worker");
  } catch (const std::exception& e) {
    report_problem(e.what());
  }
}

void Jobs::process_request(const AVFrame* left, const AVFrame* right, size_t right_index, int64_t duration_us,
                           const History::Position* position) {
  const auto request = display_.take_metrics_request();
  if (request == Display::MetricsRequest::None) return;
  const auto& options = config_.metrics;
  if (request != Display::MetricsRequest::Frame) {
    display_.notify_user(options.external() ? "Wait for a synchronized pair and try again."
                                            : "Built-in metrics are frame-only. Use M or select PixVQA with --metrics.");
    return;
  }
  if (!left || !right) return report_problem("no synchronized pair at this position");
  if (!options.external()) {
    display_.print_builtin_metrics(left, right);
    return;
  }
  if (pending_) return busy();
  const bool swapped = display_.get_swap_left_right();
  const auto* clock = swapped ? right : left;
  const pixvqa_ipc::PairView pair{left, right, position ? position->pts : clock->pts,
                                 position ? position->duration : duration_us, position ? position->shift : 0};
  const auto selected = options.expand(config_.native_hdr, false);
  if (!selected.empty() && std::all_of(selected.begin(), selected.end(), [](const std::string& name) {
        return name == "xpsnr" || name == "simplevqa";
      })) {
    report_problem("Temporal metrics need Ctrl+M (buffer) or Alt+M (capture) and a supporting worker.");
  } else {
    pixvqa_ipc::FrameContext ctx;
    ctx.duration_us = pair.duration;
    if (position) ctx.rate = position->rate;
    if (prepare(left, right, right_index, ctx)) {
      std::string error;
      if (client_->submit(pair, ctx, error)) {
        pending_ = true;
        context_ = ctx;
        last_status_.clear();
        progress("frame");
      } else {
        report_problem(error);
      }
    }
  }
  if (options.builtin) {
    std::cout << (config_.native_hdr ? "Built-in PQ luminance" : "Built-in VMAF reference=visual-right test=visual-left");
    if (pending_) std::cout << " job=" << client_->last_id();
    std::cout << " pts-us=" << time_text(pair.pts) << " left-key=" << FrameMetadata::make_frame_key(left)
              << " right-key=" << FrameMetadata::make_frame_key(right) << std::endl;
    display_.print_builtin_metrics(left, right);
  }
}

bool Jobs::prepare(const AVFrame* left, const AVFrame* right, size_t right_index, pixvqa_ipc::FrameContext& ctx) {
  const auto& options = config_.metrics;
  const auto requested = options.roi == Region::Full ? SDL_Rect{0, 0, left->width, left->height} : display_.get_visible_roi_in_single_frame_coordinates();
  auto roi = hdr_luminance_metrics::intersect_native_valid_metrics_roi(
      config_.conversion_fit, left->width, left->height, FrameMetadata::get_original_width(left, left->width), FrameMetadata::get_original_height(left, left->height),
      FrameMetadata::get_original_width(right, right->width), FrameMetadata::get_original_height(right, right->height), requested);
  if (roi.w <= 0 || roi.h <= 0) {
    if (!(ctx.mode == Mode::Frame ? options.frame_nr() : options.sequence_nr())) {
      report_problem("no overlapping picture content");
      return false;
    }
    roi = {};
  }
  if (!client_) start_client(left, right);
  if (!client_) return false;
  ctx.region = roi;
  ctx.right_index = right_index;
  ctx.swapped = display_.get_swap_left_right();
  ctx.fit = config_.conversion_fit;
  const auto& rendition = config_.right_videos.at(right_index);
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
  if (!pending_ || discarded_) return;
  if (!client_->cancel()) return;
  discarded_ = true;
  capture_.open = false;
  report_problem("job " + std::to_string(client_->last_id()) + " cancelled (" + reason + ")");
}

void Jobs::input(const Window& window, size_t right_index, bool seeking, bool unseekable) {
  const bool swapped = display_.get_swap_left_right();
  if (preload_pending_ && !seeking) {
    pixvqa_ipc::PairView pair;
    if (window.read(window.history.displayed(), swapped, pair)) start_client(pair.left, pair.right);
  }
  if (pending_ && context_.mode == Mode::Capture &&
      (seeking || context_.right_index != right_index || context_.swapped != swapped || fast_alignment_ != display_.get_fast_input_alignment())) {
    cancel("seek, rendition or alignment changed");
  }
  const auto request = display_.metrics_request();
  if (request == Display::MetricsRequest::None || request == Display::MetricsRequest::Frame) {
    poll();
    if (!seeking && request == Display::MetricsRequest::Frame && config_.metrics.external()) {
      pixvqa_ipc::PairView pair;
      const auto serial = window.history.displayed();
      const auto* position = window.history.get(serial);
      if (position && window.read(serial, swapped, pair)) {
        process_request(pair.left, pair.right, right_index, pair.duration, position);
      }
    }
    return;
  }
  display_.take_metrics_request();
  const auto mode = request == Display::MetricsRequest::Buffer ? Mode::Buffer : Mode::Capture;
  if (pending_ && context_.mode == mode) {
    cancel("shortcut pressed again");
    poll();
    return;
  }
  poll();
  if (pending_) return busy();
  if (seeking) return report_problem("wait for synchronization after the seek");
  const auto& history = window.history;
  const auto first = mode == Mode::Buffer ? history.oldest() : history.displayed();
  const auto last = mode == Mode::Buffer ? history.newest() : first;
  const auto* start = history.get(first);
  if (!start) return report_problem("no synchronized pair at this position");
  if (last - first >= pixvqa_ipc::Client::max_sequence_pairs) return report_problem("reduce --frame-buffer-size or stream with Alt+M");
  if (mode == Mode::Capture && start->pts == INT64_MIN) return report_problem("timed capture requires media timestamps");

  std::vector<pixvqa_ipc::PairView> pairs;
  for (auto serial = first; serial <= last; ++serial) {
    const auto* pos = history.get(serial);
    if (!pos || !same_rate(start->rate, pos->rate)) return report_problem("comparison rate changed within the buffer");
    pairs.emplace_back();
    if (!window.read(serial, swapped, pairs.back())) return report_problem("synchronized frames are no longer available");
  }
  pixvqa_ipc::FrameContext ctx;
  ctx.mode = mode;
  ctx.rate = start->rate;
  if (!prepare(pairs.front().left, pairs.front().right, right_index, ctx)) return;
  std::string error;
  if (!client_->sequence(pairs, ctx, error)) return report_problem(error);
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
  progress(mode == Mode::Buffer ? "buffer" : "capture");
}

void Jobs::busy() {
  const char* action = context_.mode == Mode::Buffer ? "buffer, Ctrl+M to cancel" :
                       context_.mode == Mode::Capture ? "capture, Alt+M to cancel" : "frame, wait for the result";
  report_problem("job " + std::to_string(client_->last_id()) + " active (" + action + ")");
  last_progress_ = SDL_GetTicks();
}

void Jobs::progress(const std::string& activity) {
  using pixvqa_ipc::Stage;
  const auto stage = client_->stage();
  const auto now = SDL_GetTicks();
  const bool saving = stage == Stage::Exporting || stage == Stage::Publishing;
  const std::string status = saving ? "saving report" : stage == Stage::Loading ? "loading models" :
                             stage == Stage::Connecting ? "starting worker" :
                             stage == Stage::Finishing ? "finishing scores" : activity;
  if (!last_status_.empty() && now - last_progress_ < (status == last_status_ ? 750u : 150u)) return;
  const bool waiting = status == "capture waiting for forward playback";
  std::ostringstream line;
  line << "PixVQA";
  if (pending_) line << " job " << client_->last_id();
  if (!waiting) line << " " << status;
  if (pending_) {
    const auto count = client_->processed();
    if (context_.mode == Mode::Capture) {
      line << "  " << std::setprecision(4) << capture_.seconds << "/" << config_.metrics.duration << " s";
      if (!waiting && stage == Stage::Scoring) line << " (" << count << " processed)";
    } else if (context_.mode == Mode::Buffer) {
      line << "  " << count << "/" << buffer_count_ << " pairs";
    }
    if (context_.mode != Mode::Frame && stage != Stage::Publishing) {
      line << '\n';
      if (waiting) line << "Space to play  ";
      line << (context_.mode == Mode::Buffer ? "Ctrl+M" : "Alt+M") << " to cancel";
    }
  }
  display_.set_pending_message(line.str());
  if (config_.verbose && status != last_status_ && status != "capture") std::cout << "PixVQA " << status << std::endl;
  last_status_ = status;
  last_progress_ = now;
}

bool Jobs::pump(const Window& window, bool eof) {
  if (!pending_ || discarded_ || context_.mode == Mode::Frame) return false;
  auto& capture = capture_;
  if (!capture.open) {
    progress(context_.mode == Mode::Buffer ? "buffer" : "finishing capture");
    return false;
  }

  const auto duration = config_.metrics.duration;
  while (capture.next <= window.history.newest()) {
    if (!client_->has_credit()) {
      progress("analysis limiting playback");
      return true;
    }
    const auto* pos = window.history.get(capture.next);
    pixvqa_ipc::PairView pair;
    if (!pos || !window.read(capture.next, context_.swapped, pair)) {
      cancel("incomplete coverage, synchronized pair lost");
      return false;
    }
    if (!same_rate(capture.rate, pos->rate) || pos->pts == INT64_MIN || pos->pts < capture.origin) {
      cancel("comparison clock changed");
      return false;
    }
    const auto index = capture.next - capture.first;
    if (capture.regular && !capture.rate.matches(capture.origin, pos->pts, index)) {
      if (capture.unseekable) {
        cancel("incomplete coverage, discontinuous input timestamps");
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
    std::string error;
    if (!client_->append(pair, error)) {
      poll();
      if (pending_) cancel(error);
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
    progress("analysis limiting playback");
    return true;
  }
  if (!display_.get_play() || display_.get_buffer_play_loop_mode() != Display::Loop::Off) {
    progress("capture waiting for forward playback");
  } else {
    progress("capture");
  }
  return false;
}

void Jobs::poll() {
  if (!client_) return;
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
    const auto files = [&] {
      for (const auto& file : result.files) std::cout << "Saved PixVQA job " << result.id << " to " << file << std::endl;
      if (!result.export_error.empty()) std::cerr << "PixVQA export failed for job " << result.id << ": " << result.export_error << std::endl;
    };
    if (!result.error.empty()) {
      files();
      if (result.id) {
        std::cerr << "PixVQA #" << result.id << " left-key=" << result.left_key << " right-key=" << result.right_key
                  << " pts-us=" << time_text(result.first.pts) << " status=failed" << std::endl;
      }
      report_problem(result.error);
      continue;
    }
    if (config_.verbose) std::cout << "PixVQA worker " << result.worker << std::endl;
    if (!result.id) {
      bool unavailable = false;
      const auto preloaded = [&](const pixvqa_ipc::ModelInfo& model, bool simple) {
        if (!model.unavailable.empty()) {
          unavailable = true;
          std::cerr << "PixVQA " << (simple ? "simplevqa" : "cvqa-hdr-nr")
                    << " preload unavailable (" << model.unavailable << ")" << std::endl;
        } else if (config_.verbose && !model.device.empty()) {
          std::ostringstream line;
          line << "PixVQA preloaded";
          describe_model(line, model, true, simple);
          std::cout << line.str() << std::endl;
        }
      };
      preloaded(result.model, false);
      preloaded(result.simple_model, true);
      if (!pending_) display_.set_pending_message(unavailable ? "PixVQA model unavailable. See console." : "PixVQA ready");
      continue;
    }
    std::cout << report(result, config_.metrics, config_.verbose) << std::endl;
    files();
    const auto lacks = [&](const char* reason) {
      return std::any_of(result.scores.begin(), result.scores.end(), [&](const pixvqa_ipc::Score& score) {
        return score.unavailable == reason;
      });
    };
    const std::string status = result.status();
    const auto name = "PixVQA job " + std::to_string(result.id);
    std::string message;
    if (!result.export_error.empty()) message = name + " export failed. See console.";
    else if (lacks("need-32-frames")) message = "SimpleVQA needs 32 frames. Use 64 for QCS.";
    else if (lacks("need-eight-spatial-samples")) message = "SimpleVQA needs eight samples. Try a longer Alt+M capture.";
    else if (lacks("need-two-complete-intervals")) message = "Need two CVQA intervals. Try a longer Alt+M capture.";
    else if (result.short_eof) message = name + " partial at EOF";
    else if (status == "unavailable" && result.left.hdr() != result.right.hdr()) message = "Mixed SDR/HDR. Use --metrics builtin for PQ luminance.";
    else if (status == "unavailable") message = name + " unavailable. See console.";
    else if (status == "partial") message = name + " partial. See console.";
    else message = name + " complete";
    if (!result.files.empty() && result.export_error.empty()) {
      const auto format = config_.metrics.export_format;
      message += format == Export::Both ? " (CSV + JSON saved)" : format == Export::Csv ? " (CSV saved)" : " (JSON saved)";
    }
    display_.set_pending_message(message + mos_lines(result));
  }
  if (preloading_ && !pending_) progress("preparing worker");
  else if (pending_ && !discarded_ && context_.mode == Mode::Frame) progress("frame");
}

}  // namespace metrics
