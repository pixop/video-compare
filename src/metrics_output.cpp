#include "metrics_output.h"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include "frame_metadata.h"
#include "pixvqa_client.h"
#include "string_utils.h"

namespace metrics {
namespace {

using pixvqa_ipc::Mode;
using pixvqa_ipc::Result;
using pixvqa_ipc::Score;

std::string label(const std::string& name) {
  if (name == "cvvdp") {
    return "ColorVideoVDP";
  }
  if (name == "hdr-chipqa") {
    return "HDR-ChipQA";
  }
  if (name == "simplevqa") {
    return "SimpleVQA";
  }
  if (name == "msssim") {
    return "MS-SSIM";
  }
  if (name == "pu21-msssim") {
    return "PU21-MS-SSIM";
  }

  return to_upper_case(name);
}

std::string position(int64_t pts) {
  return pts == INT64_MIN ? "?" : format_position(pts / 1000000.0, false);
}

std::string number(const Score& score) {
  if (score.perfect) {
    return "inf";
  }

  if (score.name.find("ssim") != std::string::npos) {
    return string_sprintf("%.5f", score.value);
  }

  if (score.name.find("psnr") != std::string::npos) {
    return string_sprintf("%.3f", score.value);
  }

  return string_sprintf("%.2f", score.value);
}

// Protocol reasons stay in verbose output and machine-readable reports.
std::string reason_text(const std::string& reason) {
  if (reason == "need-32-frames") {
    return "needs 32 frames";
  }
  if (reason == "need-eight-spatial-samples") {
    return "needs eight full intervals";
  }
  if (reason == "need-two-complete-intervals") {
    return "needs two full intervals";
  }
  if (reason == "need-two-samples") {
    return "needs two samples";
  }
  if (reason == "requires-sequence") {
    return "requires Ctrl+M or Alt+M";
  }

  if (reason == "requires-11x11") {
    return "needs at least 11x11 pixels";
  }
  if (reason == "requires-22x22") {
    return "needs at least 22x22 pixels";
  }
  if (reason == "extreme-aspect-ratio") {
    return "needs a less extreme aspect ratio";
  }
  if (reason == "nr-region-too-large") {
    return "needs a smaller picture";
  }

  if (reason == "requires-bt2020-hdr") {
    return "requires BT.2020 for HDR";
  }

  if (reason == "missing-python") {
    return "requires Python. Check the PixVQA configuration";
  }
  if (reason == "missing-vmaf-model" || reason == "invalid-vmaf-model") {
    return "needs a valid VMAF model in PixVQA";
  }
  if (reason == "out-of-memory") {
    return "ran out of memory. Try device=cpu";
  }
  if (reason == "load-timeout" || reason == "inference-timeout") {
    return "timed out";
  }

  if (reason == "unsupported-transfer") {
    return "requires SDR, PQ or HLG";
  }
  if (reason == "unsupported-sdr-matrix" || reason == "unsupported-sdr-primaries" || reason == "unknown-source-range-or-depth") {
    return "needs valid input color information";
  }
  if (reason == "requires-sdr" || reason == "requires-sdr-rgb24") {
    return "requires SDR";
  }
  if (reason == "requires-hdr-pair") {
    return "requires two HDR inputs";
  }
  if (reason == "mixed-sdr-hdr-use-builtin") {
    return "requires matching inputs. Try --metrics builtin for mixed SDR and HDR";
  }
  if (reason == "different-sample-domains") {
    return "requires matching color spaces";
  }

  if (reason == "vmaf-needs-1080p-or-2160p") {
    return "requires 1920x1080 or 3840x2160";
  }
  if (reason == "vmaf-distance-for-resolution") {
    return "needs 3h or 5h at 1080p, 1.5h or 3h at 2160p";
  }

  if (reason == "cvvdp-needs-16x16") {
    return "needs at least 16x16 pixels";
  }
  if (reason == "cambi-needs-216x216") {
    return "needs at least 216x216 pixels";
  }
  if (reason == "chipqa-needs-52x52") {
    return "needs at least 52x52 pixels";
  }
  if (reason == "need-five-frames") {
    return "needs at least five frames";
  }

  if (reason == "incompatible-cvvdp-display") {
    return "cannot use this display. Try cvvdp-display=auto";
  }
  if (reason == "requires-bt709") {
    return "requires BT.709 for SDR";
  }
  if (reason == "libvmaf-unavailable") {
    return "requires PixVQA with libvmaf";
  }

  if (reason == "unknown-cadence") {
    return "requires a known frame rate";
  }
  if (reason == "irregular-cadence") {
    return "requires evenly spaced frames";
  }
  if (reason == "unsupported-cadence") {
    return "cannot use this frame rate";
  }

  if (reason == "requires-even-dimensions") {
    return "requires even width and height";
  }
  if (reason == "no-visible-content") {
    return "needs a visible picture";
  }
  if (reason == "no-overlapping-content") {
    return "needs overlapping pictures";
  }

  if (reason == "unsupported-device") {
    return "cannot use this device. Try device=auto";
  }
  if (reason == "unsupported-metric" || reason == "worker-unsupported" || reason == "update-pixvqa") {
    return "requires a newer PixVQA";
  }
  if (reason.find("not-configured") != std::string::npos || reason == "invalid-learned-config" || reason.find("missing-") == 0) {
    return "is not configured in PixVQA";
  }

  if (reason == "calibration-unavailable") {
    return "calibration unavailable";
  }
  if (reason == "incomplete-samples" || reason == "no-valid-samples") {
    return "incomplete";
  }

  return "unavailable (use -v for details)";
}

std::string issue(const Result& result, const Score& score, const Options& options) {
  std::string text = reason_text(score.unavailable);

  if (score.unavailable == "vmaf-needs-1080p-or-2160p" && options.roi != Region::Full) {
    const auto& a = result.left.active;
    const auto& b = result.right.active;

    if (pixvqa_ipc::vmaf_geometry(std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x), std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y))) {
      text += ". Try --metrics-options roi=full";
    }
  }

  if (score.unavailable == "need-two-complete-intervals") {
    const auto step = result.context.rate.interval(options.cvqa_interval);

    if (step) {
      text = "needs " + std::to_string(2 * step) + " frames at this sampling interval";
    } else {
      text += ". Try a longer capture";
    }
  }

  return text;
}

std::string qcs_issue(const Result& result, const Score& score) {
  if (score.windows && result.simple.fixed && score.qcs_unavailable == "need-two-samples") {
    return "QCS needs 64 frames";
  }

  return "QCS " + reason_text(score.qcs_unavailable);
}

void print_score(std::ostream& out, const Result& result, const Score& score, const Options& options) {
  const bool frame = result.context.mode == Mode::Frame;

  out << label(score.name);

  if (!score.unavailable.empty()) {
    out << " " << issue(result, score, options);
    return;
  }

  out << "(" << number(score) << (score.name == "cvvdp" ? " JOD)" : ")");

  if (frame && score.name == "vmaf" && options.builtin) {
    out << " (estimate, left reference)";
  } else if (frame && (score.name == "vmaf" || score.name == "cvqa-hdr-nr")) {
    out << " (estimate)";
  }

  if (!score.mos_method.empty()) {
    out << string_sprintf(", est. MOS(%.2f)", score.estimated_mos);

    if (score.mos_method != "anchor") {
      out << " [" << score.mos_height << "p, " << score.mos_method << "]";
    }
  } else if (!score.mos_unavailable.empty()) {
    out << ", MOS " << reason_text(score.mos_unavailable);
  }

  if (!frame && options.qcs && score.supports_qcs()) {
    if (score.qcs_unavailable.empty()) {
      out << string_sprintf(", QCS(%.1f%%)", score.qcs);
    } else if (score.qcs_unavailable != "disabled") {
      out << ", " << qcs_issue(result, score);
    }
  }

  if (score.windows && score.samples.size() > 1 && score.samples.size() <= 8) {
    out << "  Predictions(";

    for (size_t i = 0; i < score.samples.size(); ++i) {
      if (i) {
        out << ", ";
      }

      out << string_sprintf("%.2f", score.samples[i].value);
    }

    out << ")";
  }

  if (score.excluded) {
    out << " (" << score.excluded << " skipped)";
  }

  if ((score.name == "vmaf" || (score.name == "cvvdp" && result.cvvdp_display == "standard_hdr_pq")) && (result.left.transfer == "hlg" || result.right.transfer == "hlg")) {
    out << " [HLG → PQ]";
  }

  if (!score.side.empty()) {
    const auto& p = score.side == "left" ? result.left : result.right;

    if (p.transfer == "hlg" && score.name == "hdr-chipqa") {
      out << " [experimental HLG]";
    } else if (p.transfer == "hlg") {
      out << " [HLG → PQ, " << p.peak << " nits]";
    }

    if (p.nr.str() != p.active.str()) {
      out << "  (" << p.nr.x << "," << p.nr.y << ")-(" << p.nr.x + p.nr.w - 1 << "," << p.nr.y + p.nr.h - 1 << ")";
    }
  }
}

std::string summary(const Result& result, const Options& options) {
  const auto& ctx = result.context;
  const bool frame = ctx.mode == Mode::Frame;
  std::ostringstream out;

  out << "PixVQA";

  if (!frame) {
    out << (ctx.mode == Mode::Buffer ? " buffer" : " capture");
  }

  out << ": [" << position(result.first.left_pts) << "|" << position(result.first.right_pts) << "]";

  if (ctx.right_index) {
    out << " [Right " << ctx.right_index + 1 << "]";
  }

  if (ctx.swapped) {
    out << " [swapped]";
  }

  if (frame) {
    bool first = true;

    for (const auto& score : result.scores) {
      if (!score.side.empty() || !score.unavailable.empty()) {
        continue;
      }

      out << (first ? " " : ", ");

      print_score(out, result, score, options);
      first = false;
    }
  } else if (!result.timeline.empty()) {
    out << " " << result.timeline.size() << (result.timeline.size() == 1 ? " frame" : " frames");

    if (result.span_us) {
      out << string_sprintf(" (%.2f s)", result.span_us / 1000000.0);
    }

    if (result.short_eof) {
      out << " [capture ended early]";
    }
  }

  const auto& r = ctx.region;

  const bool paired = std::any_of(result.scores.begin(), result.scores.end(), [](const Score& s) { return s.side.empty(); });

  if (paired && r.w > 0 && r.h > 0 && (r.w < result.canvas.width || r.h < result.canvas.height)) {
    out << "  (" << r.x << "," << r.y << ")-(" << r.x + r.w - 1 << "," << r.y + r.h - 1 << ")";
  }

  for (const auto& score : result.scores) {
    if (frame && score.side.empty() && score.unavailable.empty()) {
      continue;
    }

    // A missing model or short buffer often affects both sides.
    const bool both = !score.unavailable.empty() && !score.side.empty() &&
                      std::any_of(result.scores.begin(), result.scores.end(), [&](const Score& other) { return other.name == score.name && other.side != score.side && other.unavailable == score.unavailable; });

    if (both && score.side == "right") {
      continue;
    }

    out << "\n  ";

    if (!both && !score.side.empty()) {
      out << (score.side == "left" ? "Left   " : "Right  ");
    }

    print_score(out, result, score, options);
  }

  if (result.simple_sampling == "legacy") {
    out << "\n  Update PixVQA for 32-frame SimpleVQA windows and QCS.";
  }

  return out.str();
}

// Detailed output for --verbose. Keep the protocol fields and individual samples here.
std::string time_text(int64_t pts) {
  return pts == INT64_MIN ? "unknown" : std::to_string(pts);
}

void describe(std::ostream& out, const fipc::Picture& p) {
  out << p.transfer;

  if (p.transfer == "hlg") {
    out << "(" << p.peak << "nits,gamma=" << p.gamma << ")";
  }

  if (p.applied_gain != 1) {
    out << " gain=" << p.applied_gain;
  }

  out << " color=" << p.color() << " levels=" << p.levels() << " active=" << p.active.str() << " nr=" << p.nr.str();
}

void describe_model(std::ostream& out, const std::string& metric, const pixvqa_ipc::ModelInfo& model) {
  const auto name = metric == "cvqa-hdr-nr" ? "cvqa" : metric;
  out << " " << name << "-device=" << model.device;

  if (model.fallback != "none") {
    out << " fallback=" << model.fallback;
  }

  out << " " << name << "-load=" << (model.warm ? "warm" : "cold") << " revision=" << model.revision << " checkpoint=" << model.checkpoint << (metric == "simplevqa" ? " backbone=" : " profile=") << model.profile
      << " peak-rss-bytes=" << model.rss << " peak-allocated-bytes=" << model.allocated << " peak-reserved-bytes=" << model.reserved;
}

void describe_sequence(std::ostream& out, const Result& result, const Options& options) {
  const auto& ctx = result.context;

  out << " mode=" << (ctx.mode == Mode::Buffer ? "buffer" : "capture") << " pairs=" << result.timeline.size() << " span-us=" << (result.span_us ? std::to_string(result.span_us) : "unknown");

  if (options.builtin) {
    out << " builtin=frame-only";
  }

  if (!options.qcs) {
    out << " qcs=off";
  }

  if (ctx.mode == Mode::Capture) {
    out << " requested-s=" << options.duration << " coverage=" << (!result.processed ? "unavailable" : result.short_eof ? "partial-eof" : "complete");
  }

  out << " fps=";

  if (ctx.rate.num) {
    out << ctx.rate.num << "/" << ctx.rate.den;
  } else {
    out << "unknown";
  }

  if (!result.timeline.empty()) {
    out << " start-us=" << time_text(result.timeline.front().pts) << " last-us=" << time_text(result.timeline.back().pts);
  }

  if (!result.simple_sampling.empty()) {
    out << " simplevqa-sampling=" << result.simple_sampling << " window=" << fipc::simple_window;

    const auto step = result.simple.step;

    if (step) {
      out << " step=" << step << " intervals=" << result.timeline.size() / step << " tail-frames=" << result.timeline.size() % step;
    }
  }

  if (std::any_of(result.scores.begin(), result.scores.end(), [](const Score& s) { return s.name == "cvqa-hdr-nr"; })) {
    out << " cvqa-interval=" << options.cvqa_interval;

    const auto step = ctx.rate.interval(options.cvqa_interval);

    if (step) {
      const auto seconds = ctx.rate.seconds(step);
      out << " step=" << step << " spacing-s=" << seconds << " samples-per-s=" << 1.0 / seconds << " intervals=" << result.timeline.size() / step << " tail-frames=" << result.timeline.size() % step;
    }
  }
}

void describe_consistency(std::ostream& out, const Result& result, const Score& score) {
  if (!score.unavailable.empty() && score.qcs_unavailable.empty()) {
    return;  // Skipped before ACCEPT.
  }

  out << " samples=" << score.samples.size() << " excluded=" << score.excluded;

  if (!score.sample_error.empty()) {
    out << " first-error=" << score.sample_error;
  }

  if (!score.samples.empty()) {
    out << " min=" << (score.minimum_perfect ? "inf" : fipc::decimal(score.minimum));

    if (fipc::contract(score.name).lower_is_better()) {
      const auto peak = std::max_element(score.samples.begin(), score.samples.end(), [](const pixvqa_ipc::Sample& a, const pixvqa_ipc::Sample& b) { return a.value < b.value; });

      out << " max=" << fipc::decimal(peak->value);
    }

    out << " worst-index=" << score.worst_index << " worst-pts-us=" << time_text(result.timeline.at(score.worst_index).pts);
  }

  if (score.supports_qcs() && score.qcs_unavailable != "disabled") {
    if (score.qcs_unavailable.empty()) {
      out << " QCS=" << fipc::decimal(score.qcs) << "%";
    } else {
      out << " QCS=unavailable(" << score.qcs_unavailable << ")";
    }

    out << " bounds=" << fipc::decimal(score.bounds.first) << ":" << fipc::decimal(score.bounds.second);
  }

  if (score.windows && result.simple.fixed && score.qcs_unavailable == "need-two-samples") {
    out << " (64 frames needed for QCS)";
  }

  if (score.windows && score.samples.size() > 1 && score.samples.size() <= 8) {
    out << " predictions=[";

    for (size_t i = 0; i < score.samples.size(); ++i) {
      const auto& sample = score.samples[i];

      if (i) {
        out << ",";
      }

      out << sample.index << ":" << sample.value;
    }

    out << "]";
  }

  for (const auto& sample : score.samples) {
    const auto& t = result.timeline.at(sample.index);

    out << "\n    sample metric=" << score.name << " side=" << (score.side.empty() ? "pair" : score.side) << " index=" << sample.index << " pts-us=" << time_text(t.pts) << " duration-us=" << t.duration << " shift-us=" << t.shift
        << " left-key=" << FrameMetadata::make_frame_key(t.left_pts, t.left_generation) << " right-key=" << FrameMetadata::make_frame_key(t.right_pts, t.right_generation);

    if (score.name == "cvqa-hdr-nr") {
      out << " raw=" << fipc::decimal(sample.raw);
    }

    out << " value=" << (sample.perfect ? "inf" : fipc::decimal(sample.value));
  }
}

std::string diagnostics(const Result& result, const Options& options) {
  const bool sequence = result.context.mode != Mode::Frame;
  const auto& ctx = result.context;
  const auto& roi = ctx.region;
  const std::string rendition = "right-" + std::to_string(ctx.right_index + 1);

  std::ostringstream out;

  // A no-reference request uses each input's own picture. A paired ROI
  // would be misleading when zoomed, with padding or with no overlap.
  const bool nr_only = std::all_of(result.scores.begin(), result.scores.end(), [](const Score& score) { return is_no_reference(score.name); });

  out << "PixVQA #" << result.id << (nr_only ? " left=" : " reference=") << (ctx.swapped ? rendition : "left") << "[" << result.left_key << "]" << (nr_only ? " right=" : " test=") << (ctx.swapped ? "left" : rendition) << "["
      << result.right_key << "]";

  if (!nr_only) {
    out << " roi=" << roi.w << "x" << roi.h << "+" << roi.x << "+" << roi.y;
  }

  out << std::setprecision(9) << (nr_only ? " left-color=" : " ref-color=");

  describe(out, result.left);

  out << (nr_only ? " right-color=" : " test-color=");

  describe(out, result.right);

  const auto& t = result.first;

  out << " status=" << result.status() << " canvas=" << result.canvas.width << "x" << result.canvas.height << " sources=" << result.left_source.width << "x" << result.left_source.height << "/" << result.right_source.width << "x"
      << result.right_source.height << " pts-us=" << time_text(t.pts) << " left-pts-us=" << time_text(t.left_pts) << " right-pts-us=" << time_text(t.right_pts) << " shift-us=" << t.shift;

  bool sample = false, pu = false, xpsnr = false;
  std::string clamp;

  for (const auto& score : result.scores) {
    if (!score.unavailable.empty() || !score.side.empty()) {
      continue;
    }

    if (fipc::pu21(score.name)) {
      pu = true;
      clamp = score.clamp;
    } else if (score.name == "xpsnr") {
      xpsnr = true;
    } else if (score.name != "vmaf" && score.name != "cvvdp") {
      sample = true;
    }
  }

  if (sample) {
    out << " converted-comparison-pixels=";

    if (result.left.rgb_depth == 8) {
      out << "rgb24->bt709-limited-420p8";
    } else {
      out << "rgb48le->" << (result.left.hdr() ? "bt2020nc" : "bt709") << "-limited-444p16";
    }
  }

  if (xpsnr) {
    out << " xpsnr-input=";

    if (result.left.rgb_depth == 8) {
      out << "rgb24->bt709-limited-420p8";
    } else {
      out << "rgb48le->" << (result.left.hdr() ? "bt2020nc" : "bt709") << "-limited-444p10";
    }

    out << " xpsnr-order=" << (ctx.rate.num / ctx.rate.den < 32 ? 1 : 2);
  }

  if (!result.cambi.version.empty()) {
    out << " cambi-input=limited-luma" << result.cambi.depth << " libvmaf=" << result.cambi.version << " commit=" << result.cambi.commit;
  }

  const auto& vmaf = result.vmaf;

  if (!vmaf.model.empty()) {
    out << " vmaf-model=" << vmaf.model << " vmaf-input=";

    if (result.left.hdr()) {
      if (result.left.transfer == "hlg" || result.right.transfer == "hlg") {
        out << "HLG → PQ ";
      }

      out << "bt2020nc-pq";
    } else {
      out << "bt709";
    }

    out << "-limited-420p" << vmaf.depth;

    if (!sequence) {
      out << " fps=" << ctx.rate.num << "/" << ctx.rate.den;
    }

    out << " model-sha256=" << vmaf.sha256 << " libvmaf=" << vmaf.version << " commit=" << vmaf.commit << " zimg=" << vmaf.zimg << " color-ref=" << vmaf.color_ref << " color-dist=" << vmaf.color_dist;
  }

  if (pu) {
    out << " pu21=bt2020-display-nits";

    if (clamp != "none") {
      out << " pu21-clamped=" << clamp;
    }
  }

  if (!result.device.empty()) {
    out << " " << result.device;
  }

  for (const auto& entry : result.models) {
    const auto& metric = entry.first;
    const auto& model = entry.second;

    if (metric == "cvvdp" || metric == "hdr-chipqa") {
      if (metric == "cvvdp") {
        out << " cvvdp-display=" << result.cvvdp_display;
      }

      out << " " << metric << "-device=" << model.device << " " << metric << "-revision=" << model.revision << " " << metric << "-load=" << (model.warm ? "warm" : "cold");

      if (model.fallback != "none") {
        out << " " << metric << "-fallback=" << model.fallback;
      }

      if (metric == "cvvdp" && result.cvvdp_display == "standard_hdr_pq" && (result.left.transfer == "hlg" || result.right.transfer == "hlg")) {
        out << " cvvdp-input=HLG → PQ";
      }
    } else {
      describe_model(out, metric, model);
    }
  }

  if (sequence) {
    describe_sequence(out, result, options);
  }

  for (const auto& score : result.scores) {
    out << (sequence ? "\n  " : " ") << score.name;

    if (!score.side.empty()) {
      out << "[" << score.side << "]";
    }

    out << "=";

    if (!score.unavailable.empty()) {
      out << "unavailable(" << score.unavailable << ")";
    } else if (score.perfect) {
      out << "inf";
    } else {
      if (sequence) {
        out << fipc::decimal(score.value);
      } else {
        out << score.value;
      }

      if (!sequence && score.name == "vmaf") {
        out << " (single-frame estimate)";
      }

      if (!score.mos_method.empty()) {
        out << " estimated-mos=" << fipc::decimal(score.estimated_mos) << " (" << score.mos_method << ", " << score.mos_height << "p)";
        out << " mos-version=" << score.mos_version;
      } else if (!score.mos_unavailable.empty()) {
        out << " estimated-mos=unavailable(" << score.mos_unavailable << ")";
      }

      if (!score.side.empty()) {
        const auto& picture = score.side == "left" ? result.left : result.right;

        out << (sequence ? " (pooled, " : score.name == "cambi" ? " (" : " (single-frame estimate, ");

        if (picture.transfer == "hlg" && score.name == "hdr-chipqa") {
          out << "experimental HLG";
        } else if (picture.transfer == "hlg") {
          out << "HLG → PQ, " << picture.peak << " nits";
        } else {
          out << (picture.transfer == "pq" ? "PQ" : "SDR");
        }

        if (picture.nr.str() != picture.active.str()) {
          out << ", crop=" << picture.nr.str();
        }

        if (score.name == "simplevqa") {
          out << ", spatial-samples=" << score.spatial_samples;

          if (score.windows && result.simple.fixed && score.spatial_samples == 1) {
            out << ", single window";
          }
        } else if (score.name == "cambi") {
          out << ", eotf=" << score.effective;
        } else if (score.name == "cvqa-hdr-nr") {
          out << ", raw=" << fipc::decimal(score.raw) << ", effective=" << score.effective;
        }

        out << ")";
      }
    }

    if (sequence && !score.pooled_only() && (score.unavailable.empty() || !score.qcs_unavailable.empty())) {
      out << " basis=" << score.kind(ctx.mode) << " pooling=" << score.pooling();
      describe_consistency(out, result, score);
    }
  }

  return out.str();
}

}  // namespace

std::string console_report(const Result& result, const Options& options, bool verbose) {
  return verbose ? diagnostics(result, options) : summary(result, options);
}

std::string preload_message(const Result& result, bool verbose) {
  std::ostringstream out;

  for (const auto& entry : result.models) {
    const auto& metric = entry.first;
    const auto& model = entry.second;

    if (!model.unavailable.empty()) {
      out << label(metric) << " " << reason_text(model.unavailable);

      if (verbose) {
        out << " (" << model.unavailable << ")";
      }

      out << "\n";
    } else if (verbose && !model.device.empty()) {
      out << "PixVQA preloaded";

      if (metric == "cvvdp" || metric == "hdr-chipqa") {
        out << " " << metric << "-device=" << model.device << " revision=" << model.revision;
      } else {
        describe_model(out, metric, model);
      }

      out << "\n";
    }
  }

  return out.str();
}

std::string failure_message(pixvqa_ipc::ErrorCode code) {
  using pixvqa_ipc::ErrorCode;

  switch (code) {
    case ErrorCode::None:
      return {};
    case ErrorCode::NotFound:
      return "PixVQA not found. Set the path with --pixvqa.";
    case ErrorCode::Launch:
      return "Could not start PixVQA. Check --pixvqa.";
    case ErrorCode::IncompatibleWorker:
      return "Incompatible PixVQA version. Check the worker selected by --pixvqa.";
    case ErrorCode::FrameLimit:
      return "Try a shorter capture or a smaller buffer.";
    case ErrorCode::Timeout:
      return "PixVQA timed out.";
    case ErrorCode::WorkerStopped:
      return "PixVQA stopped unexpectedly.";
    case ErrorCode::SnapshotTooLarge:
      return "Buffer too large. Try Alt+M or a smaller buffer.";
    case ErrorCode::PictureTooLarge:
      return "Picture too large for PixVQA.";
    case ErrorCode::ReferenceColor:
      return "Check the color settings for the left video.";
    case ErrorCode::TestColor:
      return "Check the color settings for the right video.";
    case ErrorCode::ComparisonChanged:
      return "The input changed during measurement.";
    case ErrorCode::Cancelled:
      return "Measurement cancelled.";
    case ErrorCode::Other:
      break;
  }

  return "Could not measure quality with PixVQA. Use -v for details.";
}

std::string result_message(const Result& result, const Options& options) {
  const bool frame = result.context.mode == Mode::Frame;
  std::string title;

  if (!result.export_error.empty()) {
    title = "Could not save metrics. See console for details.";
  } else if (result.short_eof) {
    title = "Video ended before the capture finished";
  } else {
    for (const auto& score : result.scores) {
      if (!score.unavailable.empty()) {
        title = label(score.name) + " " + issue(result, score, options);
        break;
      }

      if (score.excluded) {
        title = "Some frames were skipped";
      }

      if (options.qcs && !frame && !score.qcs_unavailable.empty() && score.qcs_unavailable != "disabled") {
        title = label(score.name) + " " + qcs_issue(result, score);
      }
    }
  }

  // Keep the paired perceptual scores visible alongside no-reference scores. For
  // simpler selections the paired scores fit on one line by themselves.
  std::string scores;

  for (const auto& score : result.scores) {
    if (score.name == "vmaf" && score.unavailable.empty()) {
      scores = "  VMAF " + number(score);
    }
  }

  for (const auto& score : result.scores) {
    if (score.name == "cvvdp" && score.unavailable.empty()) {
      scores += "  ColorVideoVDP " + number(score) + " JOD";
    }
  }

  for (const auto* side : {"left", "right"}) {
    bool first = true;

    for (const auto& score : result.scores) {
      if (score.side != side || !score.unavailable.empty()) {
        continue;
      }

      scores += first ? (score.side == "left" ? "\nLeft  " : "\nRight  ") : "  |  ";

      if (!score.mos_method.empty()) {
        scores += string_sprintf("CVQA est. MOS %.2f", score.estimated_mos);
      } else {
        scores += label(score.name) + " " + number(score);
      }

      if (score.name == "hdr-chipqa" && (score.side == "left" ? result.left : result.right).transfer == "hlg") {
        scores += " (experimental HLG)";
      }

      first = false;
    }
  }

  if (title.empty()) {
    if (!frame) {
      title = result.context.mode == Mode::Buffer ? "Buffer" : "Capture";
      title += " (" + std::to_string(result.timeline.size()) + (result.timeline.size() == 1 ? " frame)" : " frames)");
    } else if (!scores.empty()) {
      const bool estimate = std::any_of(result.scores.begin(), result.scores.end(), [](const Score& score) { return score.unavailable.empty() && (score.name == "vmaf" || score.name == "cvqa-hdr-nr"); });

      title = estimate ? "Frame estimate" : "Frame";
    }
  }

  if (!result.files.empty() && result.export_error.empty()) {
    if (!title.empty()) {
      title += "  ";
    }

    title += options.export_format == Export::Both ? "CSV and JSON saved" : options.export_format == Export::Csv ? "CSV saved" : "JSON saved";
  }

  if (scores.empty()) {
    for (const auto& score : result.scores) {
      if (!score.unavailable.empty()) {
        continue;
      }

      if (!scores.empty()) {
        scores += "  |  ";
      }

      scores += label(score.name) + " " + number(score);
    }

    if (!scores.empty() && !title.empty()) {
      scores.insert(0, "\n");
    }
  }

  return title.empty() && scores.empty() ? "Metrics unavailable" : title + scores;
}

}  // namespace metrics
