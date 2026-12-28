#include "pixvqa_reply.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include "string_utils.h"

namespace pixvqa_ipc {
namespace response {
using fipc::Record;
using fipc::require;

namespace {
void memory(const Record& reply, ModelInfo& model) {
  model.rss = reply.integer("rss");
  model.allocated = reply.integer("allocated");
  model.reserved = reply.integer("reserved");
  require(model.allocated <= model.reserved, "invalid learned memory statistics");
}

void native_score(const Record& reply, Score& score, const Result& result) {
  if (fipc::pu21(score.name)) {
    reply.check("SCORE", {"id", "index", "metric", "value", "clamp"});
    score.clamp = reply.get("clamp");
    require(score.clamp == "none" || score.clamp == "left" || score.clamp == "right" || score.clamp == "both",
            "invalid PU21 clamp status");
  } else {
    reply.check("SCORE", {"id", "index", "metric", "value"});
  }
  const auto& value = reply.get("value");
  score.perfect = fipc::psnr_metric(score.name) && value == "inf";
  if (score.perfect) return;
  score.value = parse_strict_double(value);
  // PU21 has nominal peak 256 and can have negative PSNR on bright HDR.
  if (score.name == "psnr") require(score.value >= 0, "invalid PSNR");
  else if (score.name == "cvvdp") require(score.value <= 10, "invalid ColorVideoVDP JOD");
  else if (score.name == "vmaf") {
    const double ceiling = result.vmaf.model.find("_3d0h_2160") == std::string::npos ? 100 : 110;
    require(score.value >= 0 && score.value <= ceiling, "invalid VMAF");
  } else if (!fipc::psnr_metric(score.name)) {
    require(score.value >= -1.00001 && score.value <= 1.00001, "invalid similarity");
  }
}

void check_windows(const Score& score, const fipc::SimpleSchedule& simple) {
  if (!score.unavailable.empty()) {
    require(score.samples.empty(), "partial SimpleVQA regression trace");
    return;
  }
  require(!score.excluded && score.samples.size() >= simple.minimum(), "incomplete SimpleVQA windows");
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

void pooled(const Record& reply, Score& score, Result& result) {
  reply.check("POOLED", {"id", "metric", "side", "samples", "value", "reason", "rss", "allocated", "reserved"});
  require(reply.get("metric") == score.name && reply.get("side") == score.side, "wrong pooled metric");
  const bool is_chip = score.name == "hdr-chipqa";
  if (is_chip) {
    require(reply.integer("samples") == result.timeline.size(), "wrong HDR-ChipQA frame count");
  } else {
    const auto step = result.simple.step;
    score.spatial_samples = reply.integer("samples");
    require(step && score.spatial_samples == result.timeline.size() / step, "wrong spatial sample count");
  }
  memory(reply, result.models.at(score.name));
  if (reply.get("reason") == "none") {
    require(is_chip ? result.timeline.size() >= fipc::chipqa_min_frames : score.spatial_samples >= result.simple.minimum(),
            "insufficient samples");
    score.value = parse_strict_double(reply.get("value"));
  } else {
    require(reply.get("value") == "none", "unexpected pooled score");
    score.unavailable = reply.get("reason");
  }
}

void read_mos(const Record& reply, Score& score) {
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

void read_qcs(const Record& reply, Score& score, const metrics::Options& options) {
  const auto& why = reply.get("qcs-reason");
  if (!score.supports_qcs()) {
    require(why == "not-applicable" && reply.get("qcs") == "none" && reply.get("lower") == "none" &&
            reply.get("upper") == "none", "unexpected QCS fields");
    return;
  }
  const auto custom = options.ranges.find(score.name);
  score.bounds = custom == options.ranges.end() ? fipc::default_bounds(score.name) : custom->second;
  require(parse_strict_double(reply.get("lower")) == score.bounds.first &&
          parse_strict_double(reply.get("upper")) == score.bounds.second, "wrong QCS range");
  if (why == "none") {
    require(options.qcs && score.samples.size() >= 2 && score.unavailable.empty(), "unexpected QCS");
    score.qcs = parse_strict_double(reply.get("qcs"));
    require(score.qcs >= 0 && score.qcs <= 100, "invalid QCS");
  } else {
    require(reply.get("qcs") == "none" && options.qcs == (why != "disabled"), "inconsistent QCS status");
    score.qcs_unavailable = why;
  }
}

}  // namespace

ModelInfo model(const Record& reply, const std::string& metric, const std::string& requested) {
  ModelInfo model;
  const auto* asset = metric == "simplevqa" ? "backbone" : metric == "hdr-chipqa" ? "scaler" : "profile";
  if (metric == "cvvdp") {
    reply.check("CVVDP", {"id", "display", "device", "warm", "fallback", "revision", "rss", "allocated", "reserved"});
  } else {
    reply.check("LOADED", {"id", "metric", "device", "warm", "fallback", "revision", "checkpoint", asset,
                           "rss", "allocated", "reserved"});
    require(reply.get("metric") == metric, "unexpected model name");
    model.checkpoint = reply.get("checkpoint");
    model.profile = reply.get(asset);
  }
  const auto& device = reply.get("device");
  if (metric == "hdr-chipqa") require(device == "cpu", "HDR-ChipQA requires CPU");
  else require((device == "cpu" && (requested == "cpu" || requested == "auto")) ||
               (device == "cuda" && (requested == "cuda" || requested == "gpu" || requested == "auto")) ||
               (device == "mps" && requested == "mps" && reply.get("fallback") == "none"),
               "unexpected learned device");
  require(reply.get("warm") == "yes" || reply.get("warm") == "no", "invalid model state");
  for (const auto* key : {"revision", "checkpoint", asset}) {
    if (metric == "cvvdp" && std::string(key) != "revision") continue;
    const auto& hash = reply.get(key);
    require(hash.size() == (std::string(key) == "revision" ? 40 : 64) &&
            hash.find_first_not_of("0123456789abcdef") == std::string::npos, "invalid model identifier");
  }
  model.device = device;
  model.warm = reply.get("warm") == "yes";
  model.fallback = reply.get("fallback");
  model.revision = reply.get("revision");
  memory(reply, model);
  return model;
}

void vmaf(const Record& reply, Result& result, bool wide, const std::string& distance) {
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

Score sample(const Record& reply, Result& result, const std::string& side) {
  Score score;
  score.name = reply.get("metric");
  score.side = side;
  if (reply.op == "ERROR") {
    if (side.empty()) reply.check("ERROR", {"id", "index", "metric", "reason"});
    else reply.check("ERROR", {"id", "index", "metric", "side", "reason"});
    score.unavailable = reply.get("reason");
  } else if (side.empty()) {
    native_score(reply, score, result);
  } else if (score.name == "simplevqa") {
    reply.check("SCORE", {"id", "index", "metric", "side", "value"});
    score.value = parse_strict_double(reply.get("value"));
  } else {
    const auto& p = side == "left" ? result.left : result.right;
    score.effective = reply.get("effective");
    score.value = parse_strict_double(reply.get("value"));
    if (score.name == "cambi") {
      reply.check("SCORE", {"id", "index", "metric", "side", "source", "effective", "value"});
      require(reply.get("source") == p.transfer && score.effective == fipc::cambi_eotf(p) && score.value >= 0,
              "invalid CAMBI transfer or score");
    } else {
      reply.check("SCORE", {"id", "index", "metric", "side", "kind", "source", "effective",
                            "raw", "value", "rss", "allocated", "reserved"});
      require(reply.get("kind") == (result.context.mode == Mode::Frame ? "single-frame" : "sample") &&
              reply.get("source") == p.transfer && score.effective == fipc::effective_transfer(p),
              "wrong estimate type or transfer");
      score.raw = parse_strict_double(reply.get("raw"));
      memory(reply, result.models.at(score.name));
    }
  }
  return score;
}

void summary(const Record& reply, Score& score, Result& result, fipc::Schedule schedule, const metrics::Options& options) {
  if (score.pooled_only()) return pooled(reply, score, result);
  const auto frames = result.timeline.size();
  const std::initializer_list<const char*> stats = {"rss", "allocated", "reserved"};
  const std::initializer_list<const char*> mos = {"estimated-mos", "mos-height", "mos-method", "mos-version", "mos-reason"};
  reply.check("SUMMARY", {"id", "metric", "side", "samples", "excluded", "value", "raw", "reason",
                          "minimum", "worst-index", "qcs", "qcs-reason", "lower", "upper"},
              score.windows ? stats : score.mos_height ? mos : std::initializer_list<const char*>{});
  const bool nr = score.name == "cvqa-hdr-nr";
  const auto n = score.samples.size();
  require(reply.get("metric") == score.name && reply.get("side") == (score.side.empty() ? "pair" : score.side), "wrong summary metric");
  require(n == reply.integer("samples") && score.excluded == reply.integer("excluded") &&
          n + score.excluded == (score.windows ? score.spatial_samples : nr ? frames / schedule.step : frames), "wrong summary counts");
  if (n) {
    const auto minimum = std::min_element(score.samples.begin(), score.samples.end(), [](const Sample& a, const Sample& b) {
      return !a.perfect && (b.perfect || a.value < b.value);
    });
    // CAMBI is a distortion measure. The first maximum is the worst frame.
    const auto worst = score.name == "cambi" ? std::max_element(score.samples.begin(), score.samples.end(),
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
  } else {
    require(n && (!nr || n >= 2) && (!(nr || fipc::deferred(score.name)) || !score.excluded), "incomplete pooled score");
    if (nr) score.raw = parse_strict_double(reply.get("raw"));
    else require(reply.get("raw") == "none", "unexpected raw score");
    score.perfect = score.minimum_perfect;
    if (score.perfect) require(reply.get("value") == "inf", "invalid perfect score");
    else score.value = parse_strict_double(reply.get("value"));
    if (score.name == "cvvdp")
      require(score.value <= 10 && (n != 1 || score.value == score.samples.front().value), "invalid ColorVideoVDP pool");
    if (score.name == "vmaf" || score.name == "cambi") {
      double sum = 0;
      for (const auto& sample : score.samples) sum += sample.value;
      require(std::abs(score.value - sum / n) < 1e-6, "inconsistent metric mean");
    }
  }
  if (score.mos_height) read_mos(reply, score);
  if (score.windows) {
    memory(reply, result.models.at(score.name));
    check_windows(score, result.simple);
  }
  read_qcs(reply, score, options);
}

}  // namespace response
}  // namespace pixvqa_ipc
