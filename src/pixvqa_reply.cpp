#include "pixvqa_reply.h"

#include <algorithm>
#include <utility>
#include "string_utils.h"

namespace pixvqa_ipc {
namespace response {
using fipc::Record;
using fipc::require;

namespace {
void memory(const Record& reply, ModelInfo& model) {
  const auto rss = reply.integer("rss");
  const auto allocated = reply.integer("allocated");
  const auto reserved = reply.integer("reserved");

  require(allocated <= reserved, "invalid learned memory statistics");

  // Both sides share a model. A failed side reports zero for unavailable counters.
  model.rss = std::max(model.rss, rss);
  model.allocated = std::max(model.allocated, allocated);
  model.reserved = std::max(model.reserved, reserved);
}

void read_value(const Record& reply, Score& score) {
  const auto& metric = fipc::contract(score.name);
  const auto& value = reply.get("value");

  score.perfect = metric.allows_perfect() && value == "inf";
  if (!score.perfect) {
    score.value = parse_strict_double(value);
    require(metric.accepts(score.value), "invalid score for " + score.name);
  }
}

void native_score(const Record& reply, Score& score) {
  if (fipc::pu21(score.name)) {
    reply.check("SCORE", {"id", "index", "metric", "value", "clamp"});
    score.clamp = reply.get("clamp");
    require(score.clamp == "none" || score.clamp == "left" || score.clamp == "right" || score.clamp == "both", "invalid PU21 clamp status");
  } else {
    reply.check("SCORE", {"id", "index", "metric", "value"});
  }

  read_value(reply, score);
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

  if (reply.get("reason") == "none") {
    require(is_chip ? result.timeline.size() >= fipc::chipqa_min_frames : score.spatial_samples >= result.simple.minimum(), "insufficient samples");
    read_value(reply, score);
  } else {
    require(reply.get("value") == "none", "unexpected pooled score");

    score.unavailable = reply.get("reason");
  }

  memory(reply, result.models.at(score.name));
}

void read_mos(const Record& reply, Score& score) {
  const auto height = score.mos_height;
  require(reply.integer("mos-height") == static_cast<uint64_t>(height), "wrong MOS source height");

  const auto& why = reply.get("mos-reason");

  if (why != "none") {
    require(reply.get("estimated-mos") == "none" && reply.get("mos-method") == "none" && reply.get("mos-version") == "none" && why == (score.unavailable.empty() ? "calibration-unavailable" : score.unavailable), "inconsistent MOS status");
    score.mos_unavailable = why;
    return;
  }

  score.estimated_mos = parse_strict_double(reply.get("estimated-mos"));
  score.mos_method = reply.get("mos-method");
  score.mos_version = reply.get("mos-version");

  require(score.unavailable.empty() && fipc::valid_mos(reply, height, score.estimated_mos), "invalid estimated MOS");
}

void read_qcs(const Record& reply, Score& score, const metrics::Options& options) {
  const auto& why = reply.get("qcs-reason");

  if (!score.supports_qcs()) {
    require(why == "not-applicable" && reply.get("qcs") == "none" && reply.get("lower") == "none" && reply.get("upper") == "none", "unexpected QCS fields");
    return;
  }

  const auto custom = options.ranges.find(score.name);
  score.bounds = custom == options.ranges.end() ? fipc::default_bounds(score.name) : custom->second;
  require(parse_strict_double(reply.get("lower")) == score.bounds.first && parse_strict_double(reply.get("upper")) == score.bounds.second, "wrong QCS range");

  if (why == "none") {
    require(options.qcs && score.samples.size() >= 2 && score.unavailable.empty(), "unexpected QCS");
    score.qcs = parse_strict_double(reply.get("qcs"));
    require(score.qcs >= 0 && score.qcs <= 100, "invalid QCS");
  } else {
    require(reply.get("qcs") == "none" && options.qcs == (why != "disabled") && why != "not-applicable", "inconsistent QCS status");
    require(why != "need-two-samples" || score.samples.size() < 2, "wrong QCS sample count");
    require(!options.qcs || score.unavailable.empty() || why == score.unavailable, "wrong QCS failure");

    score.qcs_unavailable = why;
  }
}

}  // namespace

ModelInfo model(const Record& reply, const std::string& metric, const std::string& requested) {
  ModelInfo model;

  const auto* asset = fipc::model_asset(metric);

  if (!asset) {
    reply.check("CVVDP", {"id", "display", "device", "warm", "fallback", "revision", "rss", "allocated", "reserved"});
  } else {
    reply.check("LOADED", {"id", "metric", "device", "warm", "fallback", "revision", "checkpoint", asset, "rss", "allocated", "reserved"});
    require(reply.get("metric") == metric, "unexpected model name");

    model.checkpoint = reply.get("checkpoint");
    model.profile = reply.get(asset);
  }

  fipc::check_model(reply, metric, requested);
  require(reply.get("warm") == "yes" || reply.get("warm") == "no", "invalid model state");

  model.device = reply.get("device");
  model.warm = reply.get("warm") == "yes";
  model.fallback = reply.get("fallback");
  model.revision = reply.get("revision");

  memory(reply, model);

  return model;
}

void vmaf(const Record& reply, Result& result, bool wide) {
  reply.check("VMAF", {"id", "model", "sha256", "libvmaf", "commit", "zimg", "fps-num", "fps-den", "depth", "chroma", "color-ref", "color-dist"});

  const auto& rate = result.context.rate;

  require(result.vmaf.model.empty(), "duplicate VMAF model");
  require(rate.num && rate.den && rate.num == reply.integer("fps-num", INT32_MAX) && rate.den == reply.integer("fps-den", INT32_MAX), "wrong VMAF cadence");

  const bool hdr = result.left.hdr();
  const auto color = hdr ? "limited:bt2020:pq:bt2020nc" : "unset";

  // Model selection and digest verification belong to the worker. Keep the
  // reported identity for diagnostics and exports across model revisions.
  VmafInfo m{reply.get("model"), reply.get("sha256"), reply.get("libvmaf"), reply.get("commit"), reply.get("zimg"), reply.get("color-ref"), reply.get("color-dist"), int(reply.integer("depth", 16))};
  require(m.model != "none" && fipc::valid_digest(m.sha256), "wrong VMAF model");
  require(m.color_ref == color && m.color_dist == color && m.depth == (wide ? 10 : 8) && reply.get("chroma") == "420", "wrong VMAF input representation");

  result.vmaf = std::move(m);
}

Score sample(const Record& reply, Result& result, const std::string& side) {
  Score score;
  score.name = reply.get("metric");
  score.side = side;

  if (reply.op == "ERROR") {
    if (side.empty()) {
      reply.check("ERROR", {"id", "index", "metric", "reason"});
    } else {
      reply.check("ERROR", {"id", "index", "metric", "side", "reason"});
    }

    score.unavailable = reply.get("reason");
    require(score.unavailable != "none", "missing error reason");
  } else if (side.empty()) {
    native_score(reply, score);
  } else if (score.name == "simplevqa") {
    reply.check("SCORE", {"id", "index", "metric", "side", "value"});
    read_value(reply, score);
  } else {
    const auto& p = side == "left" ? result.left : result.right;

    score.effective = reply.get("effective");
    read_value(reply, score);

    if (score.name == "cambi") {
      reply.check("SCORE", {"id", "index", "metric", "side", "source", "effective", "value"});
      require(reply.get("source") == p.transfer && score.effective == fipc::cambi_eotf(p), "invalid CAMBI transfer");
    } else {
      reply.check("SCORE", {"id", "index", "metric", "side", "kind", "source", "effective", "raw", "value", "rss", "allocated", "reserved"});
      require(reply.get("kind") == (result.context.mode == Mode::Frame ? "single-frame" : "sample") && reply.get("source") == p.transfer && score.effective == fipc::effective_transfer(p), "wrong estimate type or transfer");
      score.raw = parse_strict_double(reply.get("raw"));

      memory(reply, result.models.at(score.name));
    }
  }

  return score;
}

void summary(const Record& reply, Score& score, Result& result, fipc::Schedule schedule, const metrics::Options& options) {
  if (score.pooled_only()) {
    return pooled(reply, score, result);
  }

  const auto frames = result.timeline.size();
  const std::initializer_list<const char*> stats = {"rss", "allocated", "reserved"};
  const std::initializer_list<const char*> mos = {"estimated-mos", "mos-height", "mos-method", "mos-version", "mos-reason"};

  reply.check(
      "SUMMARY",
      {"id", "metric", "side", "samples", "excluded", "value", "raw", "reason", "minimum", "worst-index", "qcs", "qcs-reason", "lower", "upper"},
      score.windows      ? stats
      : score.mos_height ? mos
                         : std::initializer_list<const char*>{});

  const bool nr = score.name == "cvqa-hdr-nr";
  const auto n = score.samples.size();

  require(reply.get("metric") == score.name && reply.get("side") == (score.side.empty() ? "pair" : score.side), "wrong summary metric");
  require(n == reply.integer("samples") && score.excluded == reply.integer("excluded") && n + score.excluded == (score.windows ? score.spatial_samples : nr ? frames / schedule.step : frames), "wrong summary counts");

  if (n) {
    const auto minimum = std::min_element(score.samples.begin(), score.samples.end(), [](const Sample& a, const Sample& b) { return !a.perfect && (b.perfect || a.value < b.value); });

    const auto worst = fipc::contract(score.name).lower_is_better() ? std::max_element(score.samples.begin(), score.samples.end(), [](const Sample& a, const Sample& b) { return a.value < b.value; }) : minimum;

    score.minimum_perfect = minimum->perfect;
    score.minimum = minimum->value;
    score.worst_index = worst->index;

    require(reply.integer("worst-index") == worst->index && (minimum->perfect ? reply.get("minimum") == "inf" : parse_strict_double(reply.get("minimum")) == minimum->value), "wrong worst sample");
  } else {
    require(reply.get("minimum") == "none" && reply.get("worst-index") == "none", "unexpected minimum");
  }

  const auto& reason = reply.get("reason");

  if (reason != "none") {
    require(!n || !(score.windows || fipc::deferred(score.name)), "unexpected partial trace");
    require(reply.get("value") == "none" && reply.get("raw") == "none", "unexpected pooled score");

    score.unavailable = reason;
  } else {
    require(n && (!nr || n >= 2) && (!(nr || fipc::deferred(score.name)) || !score.excluded), "incomplete pooled score");

    if (nr) {
      score.raw = parse_strict_double(reply.get("raw"));
    } else {
      require(reply.get("raw") == "none", "unexpected raw score");
    }

    read_value(reply, score);
    require(score.perfect == score.minimum_perfect, "inconsistent perfect score");
  }

  if (score.mos_height) {
    read_mos(reply, score);
  }

  read_qcs(reply, score, options);

  if (score.windows) {
    require(!score.unavailable.empty() || (!score.excluded && n >= result.simple.minimum()), "incomplete window trace");
    memory(reply, result.models.at(score.name));
  }
}

}  // namespace response
}  // namespace pixvqa_ipc
