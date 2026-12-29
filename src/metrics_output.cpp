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

std::string position(int64_t pts) {
  return pts == INT64_MIN ? "?" : format_position(pts / 1000000.0, false);
}

std::string number(const Score& score) {
  if (score.perfect) {
    return "inf";
  }

  const auto& metric = score.metric;
  auto text = string_sprintf("%.*f", metric.decimals, score.value);

  if (!metric.unit.empty()) {
    text += " " + metric.unit;
  }

  return text;
}

// Protocol reasons stay in verbose output and machine-readable reports.
std::string reason_text(const std::string& reason) {
  if (reason == "need-two-samples") {
    return "needs two samples";
  }
  if (reason == "requires-sequence") {
    return "requires Ctrl+M or Alt+M";
  }

  if (reason == "missing-python") {
    return "requires Python. Check the PixVQA configuration";
  }
  if (reason == "out-of-memory") {
    return "ran out of memory. Try device=cpu";
  }
  if (reason == "load-timeout" || reason == "inference-timeout") {
    return "timed out";
  }

  if (reason == "mixed-sdr-hdr-use-builtin") {
    return "requires matching inputs. Try --metrics builtin for mixed SDR and HDR";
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

  if (reason == "unsupported-device") {
    return "cannot use this device. Try device=auto";
  }
  if (reason == "unsupported-metric") {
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

std::string issue(const Score& score, const Options& options, size_t frames) {
  const auto required = score.sampling.minimum * score.sampling.step;

  if (frames && frames < required) {
    return "needs " + std::to_string(required) + " frames";
  }

  auto text = score.hint.empty() ? reason_text(score.unavailable) : score.hint;

  if (score.retry_full && options.roi != Region::Full) {
    text += ". Try --metrics-options roi=full";
  }

  return text;
}

std::string qcs_issue(const Score& score) {
  if (score.sampling.step > 1 && score.qcs_unavailable == "need-two-samples") {
    return "QCS needs " + std::to_string(2 * score.sampling.step) + " frames";
  }

  return "QCS " + reason_text(score.qcs_unavailable);
}

std::string transfer_note(const Result& result, const Score& score) {
  if (score.experimental) {
    return "experimental " + to_upper_case(score.effective);
  }

  if (score.paired()) {
    return (result.left.transfer == "hlg" || result.right.transfer == "hlg") && score.effective == "pq" ? "HLG → PQ" : "";
  }

  const auto& picture = score.side == "left" ? result.left : result.right;
  if (picture.transfer == "hlg" && score.effective == "pq") {
    return string_sprintf("HLG → PQ, %.6g nits", picture.peak);
  }

  return {};
}

void print_score(std::ostream& out, const Result& result, const Score& score, const Options& options) {
  const bool frame = result.context.mode == Mode::Frame;

  out << score.metric.label;

  if (!score.unavailable.empty()) {
    out << " " << issue(score, options, result.timeline.size());
    return;
  }

  out << "(" << number(score) << ")";

  if (frame && score.paired() && score.frame_estimate() && options.builtin) {
    out << " (estimate, left reference)";
  } else if (frame && score.frame_estimate()) {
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
      out << ", " << qcs_issue(score);
    }
  }

  if (score.sampling.window && score.samples.size() > 1 && score.samples.size() <= 8) {
    out << "  Predictions(";

    for (size_t i = 0; i < score.samples.size(); ++i) {
      if (i) {
        out << ", ";
      }

      out << string_sprintf("%.*f", score.metric.decimals, score.samples[i].value);
    }

    out << ")";
  }

  if (score.excluded) {
    out << " (" << score.excluded << " skipped)";
  }

  const auto note = transfer_note(result, score);
  if (!note.empty()) {
    out << " [" << note << "]";
  }

  if (!score.paired()) {
    const auto& p = score.side == "left" ? result.left : result.right;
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
      if (!score.paired() || !score.unavailable.empty()) {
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

  const bool paired = std::any_of(result.scores.begin(), result.scores.end(), [](const Score& s) { return s.paired(); });

  if (paired && r.w > 0 && r.h > 0 && (r.w < result.canvas.width || r.h < result.canvas.height)) {
    out << "  (" << r.x << "," << r.y << ")-(" << r.x + r.w - 1 << "," << r.y + r.h - 1 << ")";
  }

  for (const auto& score : result.scores) {
    if (frame && score.paired() && score.unavailable.empty()) {
      continue;
    }

    // A missing model or short buffer often affects both sides.
    const bool both = !score.unavailable.empty() && !score.paired() &&
                      std::any_of(result.scores.begin(), result.scores.end(), [&](const Score& other) { return other.metric.name == score.metric.name && other.side != score.side && other.unavailable == score.unavailable; });

    if (both && score.side == "right") {
      continue;
    }

    out << "\n  ";

    if (!both && !score.paired()) {
      out << (score.side == "left" ? "Left   " : "Right  ");
    }

    print_score(out, result, score, options);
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
  out << " " << metric << "-device=" << model.device;

  if (!model.fallback.empty() && model.fallback != "none") {
    out << " fallback=" << model.fallback;
  }

  if (!model.revision.empty()) {
    out << " " << metric << "-load=" << (model.warm ? "warm" : "cold") << " revision=" << model.revision;
    out << " peak-rss-bytes=" << model.rss << " peak-allocated-bytes=" << model.allocated << " peak-reserved-bytes=" << model.reserved;
  }

  for (const auto& property : model.properties) {
    out << " " << metric << "-" << property.name << "=" << property.value;
  }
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

  for (const auto& setting : result.settings) {
    out << " " << setting.first << "=" << setting.second;
  }
}

void describe_consistency(std::ostream& out, const Result& result, const Score& score) {
  const auto& metric = score.metric;

  out << " samples=" << score.samples.size() << " excluded=" << score.excluded;

  if (!score.sample_error.empty()) {
    out << " first-error=" << score.sample_error;
  }

  if (!score.samples.empty()) {
    out << " min=" << (score.minimum_perfect ? "inf" : fipc::decimal(score.minimum));

    if (metric.has("lower")) {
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

  if (score.sampling.window && score.qcs_unavailable == "need-two-samples") {
    out << " (" << 2 * score.sampling.step << " frames needed for QCS)";
  }

  if (score.sampling.window && score.samples.size() > 1 && score.samples.size() <= 8) {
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

    out << "\n    sample metric=" << score.metric.name << " side=" << score.side << " index=" << sample.index << " pts-us=" << time_text(t.pts) << " duration-us=" << t.duration << " shift-us=" << t.shift
        << " left-key=" << FrameMetadata::make_frame_key(t.left_pts, t.left_generation) << " right-key=" << FrameMetadata::make_frame_key(t.right_pts, t.right_generation);

    if (metric.has("raw")) {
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
  const bool nr_only = std::all_of(result.scores.begin(), result.scores.end(), [](const Score& score) { return !score.paired(); });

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

  for (const auto& entry : result.models) {
    describe_model(out, entry.first, entry.second);
  }

  if (sequence) {
    describe_sequence(out, result, options);
  }

  for (const auto& score : result.scores) {
    out << (sequence ? "\n  " : " ") << score.metric.name;

    if (!score.paired()) {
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

      if (!sequence && score.paired() && score.frame_estimate()) {
        out << " (single-frame estimate)";
      }

      if (!score.mos_method.empty()) {
        out << " estimated-mos=" << fipc::decimal(score.estimated_mos) << " (" << score.mos_method << ", " << score.mos_height << "p)";
        out << " mos-version=" << score.mos_version;
      } else if (!score.mos_unavailable.empty()) {
        out << " estimated-mos=unavailable(" << score.mos_unavailable << ")";
      }

      if (score.metric.has("raw")) {
        out << " raw=" << fipc::decimal(score.raw);
      }
    }

    if (!score.input.empty()) {
      out << " input=" << score.input << " effective=" << score.effective;

      const auto note = transfer_note(result, score);
      if (!note.empty()) {
        out << " (" << note << ")";
      }

      if (!score.clamp.empty() && score.clamp != "none") {
        out << " clamped=" << score.clamp;
      }

      if (!score.paired()) {
        const auto& picture = score.side == "left" ? result.left : result.right;
        if (picture.nr.str() != picture.active.str()) {
          out << " crop=" << picture.nr.str();
        }

        if (!sequence && score.frame_estimate()) {
          out << " (single-frame estimate)";
        }
      }
    }

    if (sequence && score.sampling.step) {
      const auto& sampling = score.sampling;
      out << " basis=" << score.kind(ctx.mode) << " pooling=" << score.metric.pooling;

      if (sampling.window || sampling.step > 1) {
        out << " sampling=" << sampling.strategy;

        if (sampling.window) {
          out << " window=" << sampling.window;
        }

        out << " step=" << sampling.step << " offset=" << sampling.offset << " intervals=" << result.timeline.size() / sampling.step << " tail-frames=" << result.timeline.size() % sampling.step;

        if (ctx.rate.num) {
          out << " spacing-s=" << ctx.rate.seconds(sampling.step);
        }
      }
    }

    if (sequence && !score.pooled_only() && score.sampling.step) {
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
      out << model.label << " " << reason_text(model.unavailable);

      if (verbose) {
        out << " (" << model.unavailable << ")";
      }

      out << "\n";
    } else if (verbose && !model.device.empty()) {
      out << "PixVQA preloaded";

      describe_model(out, metric, model);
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
      return "Incompatible PixVQA version. Use a worker with " + fipc::protocol() + ".";
    case ErrorCode::Selection:
      return "Check the selected metrics with --metrics help.";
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
        title = score.metric.label + " " + issue(score, options, result.timeline.size());
        break;
      }

      if (score.excluded) {
        title = "Some frames were skipped";
      }

      if (options.qcs && !frame && !score.qcs_unavailable.empty() && score.qcs_unavailable != "disabled") {
        title = score.metric.label + " " + qcs_issue(score);
      }
    }
  }

  // Keep the paired perceptual scores visible alongside no-reference scores. For
  // simpler selections the paired scores fit on one line by themselves.
  std::string scores;

  for (const auto& score : result.scores) {
    if (score.paired() && score.metric.has("featured") && score.unavailable.empty()) {
      scores += "  " + score.metric.label + " " + number(score);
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
        const auto& metric = score.metric;
        scores += string_sprintf("%s est. MOS %.2f", metric.brief.c_str(), score.estimated_mos);
      } else {
        scores += score.metric.label + " " + number(score);
      }

      if (score.experimental) {
        scores += " (" + transfer_note(result, score) + ")";
      }

      first = false;
    }
  }

  if (title.empty()) {
    if (!frame) {
      title = result.context.mode == Mode::Buffer ? "Buffer" : "Capture";
      title += " (" + std::to_string(result.timeline.size()) + (result.timeline.size() == 1 ? " frame)" : " frames)");
    } else if (!scores.empty()) {
      const bool estimate = std::any_of(result.scores.begin(), result.scores.end(), [](const Score& score) { return score.unavailable.empty() && score.frame_estimate(); });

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

      scores += score.metric.label + " " + number(score);
    }

    if (!scores.empty() && !title.empty()) {
      scores.insert(0, "\n");
    }
  }

  return title.empty() && scores.empty() ? "Metrics unavailable" : title + scores;
}

}  // namespace metrics
