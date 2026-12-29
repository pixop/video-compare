#include "pixvqa_reply.h"

#include <algorithm>
#include <set>
#include <utility>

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
  score.perfect = score.metric.has("perfect") && reply.get("value") == "inf";
  score.value = score.perfect ? 0 : fipc::real(reply.get("value"));
  require(score.perfect || score.metric.accepts(score.value), "invalid score for " + score.metric.name);

  if (score.metric.has("raw")) {
    score.raw = fipc::real(reply.get("raw"));
  }
}

size_t counters(const Record& reply, const Score& score, Result& result) {
  if (!reply.fields.count("rss")) {
    return 0;
  }

  require(score.metric.preload(), "unexpected memory counters");
  memory(reply, result.models.at(score.metric.name));
  return 3;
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

  score.estimated_mos = fipc::real(reply.get("estimated-mos"));
  score.mos_method = reply.get("mos-method");
  score.mos_version = reply.get("mos-version");

  require(
      score.unavailable.empty() && score.estimated_mos >= 1 && score.estimated_mos <= 5 && score.mos_method != "none" && fipc::identifier(score.mos_method) && score.mos_version != "none" && score.mos_version.size() <= 96,
      "invalid estimated MOS");
}

void read_qcs(const Record& reply, Score& score, const metrics::Options& options) {
  const auto& why = reply.get("qcs-reason");

  if (!score.supports_qcs()) {
    require(why == "not-applicable" && reply.get("qcs") == "none" && reply.get("lower") == "none" && reply.get("upper") == "none", "unexpected QCS fields");
    return;
  }

  require(fipc::real(reply.get("lower")) == score.bounds.first && fipc::real(reply.get("upper")) == score.bounds.second, "wrong QCS range");

  if (why == "none") {
    require(options.qcs && score.samples.size() >= 2 && score.unavailable.empty(), "unexpected QCS");
    score.qcs = fipc::real(reply.get("qcs"));
    require(score.qcs >= 0 && score.qcs <= 100, "invalid QCS");
  } else {
    require(reply.get("qcs") == "none" && options.qcs == (why != "disabled") && why != "not-applicable", "inconsistent QCS status");
    require(why != "need-two-samples" || score.samples.size() < 2, "wrong QCS sample count");
    require(!options.qcs || score.unavailable.empty() || why == score.unavailable, "wrong QCS failure");

    score.qcs_unavailable = why;
  }
}

}  // namespace

ModelInfo model(const Record& reply, const fipc::Metric& metric, const std::string& requested) {
  require(reply.op == "MODEL" && reply.get("metric") == metric.name && metric.model != "none", "unexpected model");

  ModelInfo model;
  model.label = metric.label;
  model.device = reply.get("device");

  if (metric.preload()) {
    require(fipc::matches_device(metric.model == "cpu" ? "cpu" : requested, reply), "unexpected model device");
    require(reply.get("warm") == "yes" || reply.get("warm") == "no", "invalid model state");

    model.warm = reply.get("warm") == "yes";
    model.fallback = reply.get("fallback");
    model.revision = reply.get("revision");
    require(model.fallback.size() <= 80 && fipc::valid_digest(model.revision, 40), "invalid model identity");

    memory(reply, model);
  } else {
    require(model.device == "cpu", "unexpected native device");
  }

  // Prefixes carry the type. The property names belong to the worker.
  std::set<std::string> names{"device", "warm", "fallback", "revision", "peak-rss-bytes", "peak-allocated-bytes", "peak-reserved-bytes"};

  for (const auto& entry : reply.fields) {
    const auto& key = entry.first;
    const auto& value = entry.second;

    if (key == "id" || key == "metric" || key == "device" || (metric.preload() && fipc::contains({"warm", "fallback", "revision", "rss", "allocated", "reserved"}, key))) {
      continue;
    }

    const auto split = key.find('-');
    require(split != std::string::npos, "missing property type");

    const auto type = key.substr(0, split);
    const auto name = key.substr(split + 1);
    require(fipc::identifier(name) && names.insert(name).second && value.size() <= 256, "invalid or repeated model field");

    if (type == "uint") {
      reply.integer(key);
    } else if (type == "real") {
      fipc::real(value);
    } else if (type == "bool") {
      require(value == "yes" || value == "no", "invalid model flag");
    } else if (type == "hash") {
      require(fipc::valid_digest(value), "invalid model digest");
    } else {
      require(type == "text", "unknown property type");
    }

    model.properties.push_back({name, type, value});
  }

  return model;
}

void plan(const Record& reply, Score& score, uint64_t count, const Result& result) {
  require(!score.sampling.step && score.unavailable.empty(), "duplicate metric plan");

  if (reply.op == "SKIP") {
    reply.check("SKIP", {"id", "metric", "side", "reason", "hint", "retry"});
    require(reply.get("reason") != "none" && reply.get("hint").size() <= 256 && (reply.get("retry") == "none" || reply.get("retry") == "full"), "invalid skip");

    score.unavailable = reply.get("reason");
    score.retry_full = reply.get("retry") == "full";

    if (reply.get("hint") != "none") {
      score.hint = fipc::display_text(reply.get("hint"));
    }

    return;
  }

  reply.check("PLAN", {"id", "metric", "side", "input", "effective", "experimental", "sampling", "step", "offset", "minimum", "window"});

  score.input = reply.get("input");
  score.effective = reply.get("effective");
  score.experimental = reply.get("experimental") == "yes";
  require((score.experimental || reply.get("experimental") == "no") && score.input.size() <= 128 && fipc::identifier(score.effective), "invalid metric input");

  auto& s = score.sampling;
  s.strategy = reply.get("sampling");
  s.step = reply.integer("step", fipc::max_frames);
  s.offset = reply.integer("offset", fipc::max_frames);
  s.minimum = reply.integer("minimum", fipc::max_frames);
  s.window = reply.integer("window", fipc::max_frames);

  require(fipc::identifier(s.strategy) && s.offset < s.step && s.minimum && s.step * s.minimum <= fipc::max_frames && (!count || count >= s.step * s.minimum), "invalid sampling plan");

  if (result.context.mode == Mode::Frame) {
    require(!score.metric.has("sequence") && s.step == 1 && s.minimum == 1 && !s.window, "invalid frame plan");
  } else if (score.metric.has("mos")) {
    score.mos_height = (score.side == "right" ? result.right_source : result.left_source).height;
  }
}

void sample(const Record& reply, Score& score, Result& result, bool exporting) {
  const auto index = reply.integer("index");

  if (reply.op == "ERROR") {
    reply.check("ERROR", {"id", "index", "metric", "side", "reason"});
    const auto& reason = reply.get("reason");
    require(reason != "none", "empty sample error");

    if (score.sample_error.empty()) {
      score.sample_error = reason;
    }

    if (result.context.mode == Mode::Frame) {
      score.unavailable = reason;
    }

    ++score.excluded;
    if (exporting) {
      score.failures.push_back({index, reason});
    }

    return;
  }

  const auto extra = counters(reply, score, result) + score.metric.has("raw") + score.metric.has("clamp");
  require(reply.op == "SCORE" && reply.fields.size() == 5 + extra, "invalid score fields");

  if (score.metric.has("clamp")) {
    const auto& clamp = reply.get("clamp");
    require(clamp == "none" || clamp == "left" || clamp == "right" || clamp == "both", "invalid clamp status");

    if (score.clamp.empty() || score.clamp == "none") {
      score.clamp = clamp;
    } else if (clamp != "none" && clamp != score.clamp) {
      score.clamp = "both";
    }
  }

  read_value(reply, score);
  score.samples.push_back({index, score.value, score.raw, score.perfect});
}

void summary(const Record& reply, Score& score, Result& result, const metrics::Options& options) {
  const auto extra = counters(reply, score, result) + (score.mos_height ? 5 : 0);
  require(reply.op == "SUMMARY" && reply.fields.size() == 14 + extra, "invalid summary fields");

  const auto n = score.samples.size();
  const auto intervals = result.timeline.size() / score.sampling.step;
  require(n == reply.integer("samples") && score.excluded == reply.integer("excluded") && score.received() == (score.pooled_only() ? 0 : intervals), "wrong summary counts");

  if (n) {
    const auto minimum = std::min_element(score.samples.begin(), score.samples.end(), [](const Sample& a, const Sample& b) { return !a.perfect && (b.perfect || a.value < b.value); });

    const auto worst = score.metric.has("lower") ? std::max_element(score.samples.begin(), score.samples.end(), [](const Sample& a, const Sample& b) { return a.value < b.value; }) : minimum;

    score.minimum_perfect = minimum->perfect;
    score.minimum = minimum->value;
    score.worst_index = worst->index;

    require(reply.integer("worst-index") == worst->index && (minimum->perfect ? reply.get("minimum") == "inf" : fipc::real(reply.get("minimum")) == minimum->value), "wrong worst sample");
  } else {
    require(reply.get("minimum") == "none" && reply.get("worst-index") == "none", "unexpected minimum");
  }

  const auto& reason = reply.get("reason");

  if (reason != "none") {
    require(!n || score.metric.delivery != "deferred", "unexpected partial trace");
    require(reply.get("value") == "none" && reply.get("raw") == "none", "unexpected pooled score");

    score.unavailable = reason;
    score.perfect = false;
  } else {
    require((score.pooled_only() ? intervals : n) >= score.sampling.minimum && (!score.metric.has("complete") || !score.excluded), "incomplete pooled score");
    require(score.metric.has("raw") || reply.get("raw") == "none", "unexpected raw score");

    read_value(reply, score);
    require(score.pooled_only() || score.perfect == score.minimum_perfect, "inconsistent perfect score");
  }

  if (score.mos_height) {
    read_mos(reply, score);
  }

  read_qcs(reply, score, options);
}

}  // namespace response
}  // namespace pixvqa_ipc
