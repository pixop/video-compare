#include "metrics_jobs.h"

#include <iomanip>
#include <iostream>
#include <sstream>
#include "config.h"
#include "frame_metadata.h"
#include "hdr_luminance_metrics.h"

namespace metrics {
namespace {

void describe(std::ostream& out, const fipc::Picture& p, bool verbose) {
  out << p.transfer;
  if (p.transfer == "hlg") out << "(" << p.peak << "nits,gamma=" << p.gamma << ")";
  if (p.applied_gain != 1) out << " gain=" << p.applied_gain;
  if (verbose) {
    out << " color=" << p.color() << " levels=" << p.levels()
        << " active=" << p.active.str() << " nr=" << p.nr.str();
  }
}

std::string report(const pixvqa_ipc::Result& result, bool verbose) {
  const auto& ctx = result.context;
  const auto& roi = ctx.region;
  const std::string rendition = "right-" + std::to_string(ctx.right_index + 1);
  std::ostringstream out;
  out << "PixVQA #" << result.id << " reference=" << (ctx.swapped ? rendition : "left") << "[" << result.left_key << "]"
      << " test=" << (ctx.swapped ? "left" : rendition) << "[" << result.right_key << "]"
      << " roi=" << roi.w << "x" << roi.h << "+" << roi.x << "+" << roi.y;
  out << std::setprecision(9) << " ref-color=";
  describe(out, result.left, verbose);
  out << " test-color=";
  describe(out, result.right, verbose);
  bool sample = false, pu = false;
  std::string clamp;
  for (const auto& score : result.scores) {
    if (!score.unavailable.empty()) continue;
    if (fipc::pu21(score.name)) {
      pu = true;
      clamp = score.clamp;
    } else {
      sample = true;
    }
  }
  if (sample) {
    out << " converted-comparison-pixels=";
    if (result.left.rgb_depth == 8) out << "rgb24->bt709-limited-420p8";
    else out << "rgb48le->" << (result.left.hdr() ? "bt2020nc" : "bt709") << "-limited-444p16";
  }
  if (pu) {
    out << " pu21=bt2020-display-nits";
    if (clamp != "none") out << " pu21-clamped=" << clamp;
  }
  if (!result.device.empty()) out << " " << result.device;
  for (const auto& score : result.scores) {
    out << " " << score.name << "=";
    if (!score.unavailable.empty()) {
      out << "unavailable(" << score.unavailable << ")";
    } else if (score.perfect) {
      out << "inf";
    } else {
      out << score.value;
    }
  }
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
  if (config.metrics.preload) start_client();
}

void Jobs::report_problem(const std::string& reason) {
  std::cerr << "PixVQA: " << reason << std::endl;
  display_.set_pending_message("PixVQA: " + reason);
}

void Jobs::start_client() {
  try {
    client_ = std::make_unique<pixvqa_ipc::Client>(config_.metrics);
  } catch (const std::exception& e) {
    report_problem(e.what());
  }
}

void Jobs::process_request(const AVFrame* left, const AVFrame* right, size_t right_index, int64_t duration_us) {
  const auto request = display_.take_metrics_request();
  if (request == Display::MetricsRequest::None) return;
  const auto& options = config_.metrics;
  if (request != Display::MetricsRequest::Frame) {
    display_.notify_user(options.external() ? "Sequence metrics are unavailable in this build. Use M for one frame."
                                            : "Built-in metrics are frame-only. Use M or select PixVQA with --metrics.");
    return;
  }
  if (options.builtin) {
    if (options.external() && !config_.native_hdr) {
      std::cout << "Built-in VMAF reference=visual-right test=visual-left" << std::endl;
    }
    display_.print_builtin_metrics(left, right);
  }
  if (!options.external()) return;
  const auto requested = options.roi == Region::Full ? SDL_Rect{0, 0, left->width, left->height} : display_.get_visible_roi_in_single_frame_coordinates();
  const auto roi = hdr_luminance_metrics::intersect_native_valid_metrics_roi(
      config_.conversion_fit, left->width, left->height, FrameMetadata::get_original_width(left, left->width), FrameMetadata::get_original_height(left, left->height),
      FrameMetadata::get_original_width(right, right->width), FrameMetadata::get_original_height(right, right->height), requested);
  if (roi.w <= 0 || roi.h <= 0) {
    report_problem("no overlapping picture content");
    return;
  }
  if (!client_) start_client();
  if (!client_) return;
  std::string error;
  pixvqa_ipc::FrameContext ctx{roi, right_index, display_.get_swap_left_right(), duration_us};
  ctx.fit = config_.conversion_fit;
  const auto& rendition = config_.right_videos.at(right_index);
  ctx.left_settings = ctx.swapped ? rendition.hdr : config_.left.hdr;
  ctx.right_settings = ctx.swapped ? config_.left.hdr : rendition.hdr;
  if (options.roi == Region::Visible) {
    const auto visible = display_.get_visible_rois_in_single_frame_coordinates();
    ctx.left_visible = visible.first;
    ctx.right_visible = visible.second;
  }
  if (client_->submit(left, right, ctx, error)) {
    display_.set_pending_message("Computing PixVQA frame metrics...");
  } else {
    report_problem(error);
  }
}

void Jobs::poll() {
  if (!client_) return;
  pixvqa_ipc::Result result;
  while (client_->poll(result)) {
    if (!result.error.empty()) {
      report_problem(result.error);
      continue;
    }
    if (config_.verbose) std::cout << "PixVQA worker " << result.worker << std::endl;
    if (!result.id) continue;  // preload
    std::cout << report(result, config_.verbose) << std::endl;
    if (result.left.hdr() != result.right.hdr()) {
      display_.set_pending_message("Mixed SDR/HDR pair. Use --metrics builtin for PQ luminance.");
    } else if (result.device.empty()) {
      display_.set_pending_message("No applicable PixVQA metrics. See console for details.");
    } else {
      display_.set_pending_message("PixVQA frame report in console");
    }
  }
}

}  // namespace metrics
