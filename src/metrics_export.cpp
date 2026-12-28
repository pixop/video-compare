#include "metrics_export.h"

#include <SDL3/SDL_stdinc.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include "frame_metadata.h"
#include "metrics_file.h"
#include "pixvqa_client.h"
#include "version.h"

namespace metrics {
namespace {

using namespace pixvqa_ipc;
using std::string;
using std::to_string;

const char* mode_name(Mode mode) {
  return mode == Mode::Frame ? "frame" : mode == Mode::Buffer ? "buffer" : "capture";
}

// File names from the OS need not be well-formed UTF-8. Never emit a
// malformed sequence into JSON, or cut a multi-byte character in a stem.
string utf8(const string& bytes, size_t limit = string::npos) {
  string out;
  const char* p = bytes.c_str();

  while (*p && out.size() < limit) {
    char buf[5];
    const auto cp = SDL_StepUTF8(&p, nullptr);

    const auto n = static_cast<size_t>(SDL_UCS4ToUTF8(cp, buf) - buf);

    if (out.size() + n > limit) {
      break;
    }

    out.append(buf, n);
  }

  return out;
}

string basename_only(string name) {
  // Avoid exporting local paths, URL credentials and query strings.
  if (name.find("://") != string::npos) {
    name = name.substr(0, name.find_first_of("?#"));

    const auto authority = name.find("://") + 3;

    if (name.find('/', authority) == string::npos) {
      return "stream";
    }
  }

  return utf8(name.substr(name.find_last_of("/\\") + 1));
}

string stem(const string& name, const char* fallback) {
  const string base = name.substr(0, name.rfind('.'));
  string out;

  for (size_t i = 0; i < base.size(); ++i) {
    const auto c = static_cast<unsigned char>(base[i]);

    if (c == '*' || c == '?') {
      continue;
    }

    if (c == '%') {
      const auto end = base.find_first_not_of("0123456789", i + 1);

      if (end != string::npos && base[end] == 'd') {
        i = end;
        continue;
      }
    }

    out += (c < 32 || c == 127 || string("<>:\"/\\|").find(c) != string::npos) ? '_' : char(c);
  }

  if (out.empty() || out == "." || out == "..") {
    return fallback;
  }

  if (string(".-+=@ ").find(out.front()) != string::npos) {
    out.insert(0, "_");
  }

  return utf8(out, 80);
}

// A null numeric cell has an accompanying status. Retain the worker's
// binary64 precision and never put a non-JSON number into either format.
struct Value {
  enum Type { Null, Text, Number, Boolean } type{Null};
  string data;

  Value() = default;

  Value(const char* text) : type(Text), data(text) {}

  Value(string text) : type(Text), data(std::move(text)) {}

  Value(bool flag) : type(Boolean), data(flag ? "true" : "false") {}

  template <typename T, typename std::enable_if<std::is_integral<T>::value, int>::type = 0>
  Value(T n) : type(Number), data(to_string(n)) {}

  Value(double n) : type(Number), data(fipc::decimal(n)) {
    if (data.find_first_not_of("-0123456789.eE+") != string::npos) {
      throw std::runtime_error("Invalid finite metric value");
    }
  }
};

using Fields = std::vector<std::pair<string, Value>>;

Value optional(const string& text) {
  return text.empty() ? Value{} : Value(text);
}

Value timestamp(int64_t pts) {
  return pts == INT64_MIN ? Value{} : Value(pts);
}

string json_string(const string& text) {
  static const char digits[] = "0123456789abcdef";
  string result = "\"";

  for (unsigned char c : text) {
    if (c < 32) {
      result += "\\u00";
      result += digits[c >> 4];
      result += digits[c & 15];
    } else {
      if (c == '"' || c == '\\') {
        result += '\\';
      }

      result += char(c);
    }
  }

  return result + '"';
}

string object(const Fields& fields) {
  string out = "{";

  for (const auto& entry : fields) {
    if (out.size() > 1) {
      out += ',';
    }

    out += json_string(entry.first) + ':';

    const auto& value = entry.second;
    out += value.type == Value::Null ? "null" : value.type == Value::Text ? json_string(value.data) : value.data;
  }

  return out + '}';
}

string csv_cell(const string& text) {
  // Guard formula-like text in spreadsheets. A leading literal apostrophe
  // is doubled so that a reader can undo this prefix unambiguously.
  const bool guard = text.find_first_of("=+-@\t\r\n'") == 0;

  if (text.find_first_of(",\"\r\n") == string::npos) {
    return guard ? "'" + text : text;
  }

  string result = guard ? "\"'" : "\"";

  for (const char c : text) {
    if (c == '"') {
      result += '"';
    }

    result += c;
  }

  return result + '"';
}

// Fixed columns for the timeline, sample and summary tables. Infrequent
// metadata goes into field/data rows, once per job rather than per sample.
const char* const columns[] = {
    "metric",
    "side",
    "kind",

    "index",
    "pts_us",
    "duration_us",
    "shift_us",
    "left_pts_us",
    "right_pts_us",
    "left_key",
    "right_key",

    "status",
    "reason",
    "value",
    "raw",
    "device",
    "pooling",
    "effective_transfer",

    "samples",
    "excluded",
    "spatial_samples",

    "minimum_status",
    "minimum",
    "worst_index",
    "worst_pts_us",

    "qcs_status",
    "qcs_reason",
    "qcs",
    "qcs_lower",
    "qcs_upper",
    "clamp",

    "field",
    "data",

    "estimated_mos",
    "mos_height",
    "mos_method",
    "mos_version",
    "mos_reason",
};

class Report {
 public:
  Report(ReportFile* json, ReportFile* csv, const Result& result, const string& id, const std::atomic<bool>& skip) : json_(json), csv_(csv), skip_(skip) {
    if (json_) {
      json_->write("{\"schema_version\":1");
    }

    if (csv_) {
      prefix_ = "1," + csv_cell(id) + "," + to_string(result.id) + "," + mode_name(result.context.mode) + "," + result.status() + ",";
      string header = "schema_version,export_id,job_id,mode,job_status,record";

      for (const auto* key : columns) {
        header += string(",") + key;
        offsets_.emplace(key, offsets_.size());
      }

      csv_->write(header + "\r\n");
    }
  }

  void metadata(const string& name, const Fields& fields, const string& group = {}) {
    if (json_) {
      json_->write(string(group.empty() || !first_ ? ",\n" : "\n") + json_string(name) + ":" + object(fields));
      first_ = false;
    }

    if (!csv_) {
      return;
    }

    for (const auto& item : fields) {
      Fields row{{"field", item.first}, {"data", item.second}};

      if (!group.empty()) {
        row.emplace_back(group == "input" ? "side" : "metric", name);
      }

      csv_row(group.empty() ? name : group, row);
    }
  }

  void begin(const string& name, bool array) {
    if (json_) {
      json_->write(",\n" + json_string(name) + (array ? ":[" : ":{"));
    }

    first_ = true;
  }

  void row(const string& record, const Fields& fields) {
    if (skip_) {
      throw std::runtime_error("Export interrupted");
    }

    if (json_) {
      json_->write((first_ ? "\n" : ",\n") + object(fields));
      first_ = false;
    }

    if (csv_) {
      csv_row(record, fields);
    }
  }

  void end(bool array) {
    if (json_) {
      json_->write(array ? "\n]" : "\n}");
    }
  }

  void finish() {
    if (json_) {
      json_->write("\n}\n");
    }
  }

 private:
  void csv_row(const string& record, const Fields& fields) {
    std::array<const Value*, sizeof(columns) / sizeof(*columns)> cells{};

    for (const auto& entry : fields) {
      cells[offsets_.at(entry.first)] = &entry.second;
    }

    string line = prefix_ + record;

    for (const auto* value : cells) {
      line += ',';

      if (value) {
        line += value->type == Value::Text ? csv_cell(value->data) : value->data;
      }
    }

    csv_->write(line + "\r\n");
  }

  ReportFile *json_, *csv_;
  const std::atomic<bool>& skip_;
  string prefix_;
  bool first_{true};
  std::unordered_map<string, size_t> offsets_;
};

Fields timing(const Result& result, uint64_t index) {
  const auto& t = result.timeline.at(index);

  return {
      {"index", index},
      {"pts_us", timestamp(t.pts)},
      {"duration_us", t.duration > 0 ? Value(t.duration) : Value{}},
      {"shift_us", t.shift},
      {"left_pts_us", timestamp(t.left_pts)},
      {"right_pts_us", timestamp(t.right_pts)},
      {"left_key", FrameMetadata::make_frame_key(t.left_pts, t.left_generation)},
      {"right_key", FrameMetadata::make_frame_key(t.right_pts, t.right_generation)},
  };
}

Fields input(const string& file, const string& source, const Dimensions& size, const fipc::Picture& p, const string& key) {
  return {
      {"source", source},
      {"name", optional(file)},
      {"first_key", key},
      {"width", size.width},
      {"height", size.height},

      {"transfer", p.transfer},
      {"primaries", p.primaries},
      {"matrix", p.matrix},

      {"source_range", p.source_range},
      {"source_depth", p.source_depth},
      {"rgb_depth", p.rgb_depth},
      {"rgb_range", p.rgb_range},

      {"gain", p.applied_gain},
      {"sdr_white_nits", p.white},
      {"hlg_peak_nits", p.peak},
      {"hlg_system_gamma", p.gamma},

      {"active", p.active.str()},
      {"nr_roi", p.nr.str()},
  };
}

Fields model(const ModelInfo& m, const string& metric) {
  return {
      {"device", m.device},
      {"fallback", m.fallback},
      {"warm", m.warm},

      {"revision", m.revision},
      {"checkpoint_sha256", m.checkpoint},
      {string(fipc::model_asset(metric)) + "_sha256", m.profile},

      {"peak_rss_bytes", m.rss},
      {"peak_allocated_bytes", m.allocated},
      {"peak_reserved_bytes", m.reserved},
  };
}

void metadata(Report& out, const Result& r, const Options& o, const string& id, const string& left, const string& right) {
  const auto& ctx = r.context;
  const auto& rate = ctx.rate;
  const auto& roi = ctx.region;

  const bool sequence = ctx.mode != Mode::Frame;
  const auto selected = o.expand(r.left.hdr() || r.right.hdr(), sequence);
  const bool paired = !std::all_of(selected.begin(), selected.end(), is_no_reference);
  const bool cvqa = std::find(selected.begin(), selected.end(), "cvqa-hdr-nr") != selected.end();

  const auto step = sequence && cvqa ? rate.interval(o.cvqa_interval) : 0;
  const size_t count = r.timeline.size();
  const auto simple_step = r.simple.step;

  const string rendition = "right-" + to_string(ctx.right_index + 1);
  const string a = ctx.swapped ? rendition : "left", b = ctx.swapped ? "left" : rendition;

  const auto coverage = !r.error.empty() ? "failed" : !r.processed ? "unavailable" : r.short_eof ? "partial-eof" : "complete";

  out.metadata(
      "job",
      {
          {"job_id", r.id},
          {"export_id", id},
          {"mode", mode_name(ctx.mode)},
          {"status", r.status()},
          {"error", optional(utf8(r.error.detail))},
          {"player_version", VersionInfo::version},

          {"coverage", coverage},
          {"pairs", count},
          {"submitted_pairs", r.submitted},
          {"processed_pairs", r.processed},
          {"requested_s", ctx.mode == Mode::Capture ? Value(o.duration) : Value{}},

          {"start_left_pts_us", timestamp(r.first.left_pts)},
          {"start_right_pts_us", timestamp(r.first.right_pts)},
          {"start_shift_us", r.first.shift},
          {"start_pts_us", timestamp(r.first.pts)},
          {"last_pts_us", count ? timestamp(r.timeline.back().pts) : Value{}},
          {"span_us", r.span_us ? Value(r.span_us) : Value{}},

          {"fps_num", rate.num},
          {"fps_den", rate.den},
          {"tick_us", rate.tick_us},
          {"fps_confidence", rate.num ? "estimated" : "unknown"},

          {"right_index", ctx.right_index + 1},
          {"swapped", ctx.swapped},
          {"reference", paired ? Value(a) : Value{}},
          {"test", paired ? Value(b) : Value{}},

          {"width", r.canvas.width},
          {"height", r.canvas.height},
          {"fit", conversion_fit_to_string(ctx.fit)},
          {"roi_x", paired ? Value(roi.x) : Value{}},
          {"roi_y", paired ? Value(roi.y) : Value{}},
          {"roi_width", paired ? Value(roi.w) : Value{}},
          {"roi_height", paired ? Value(roi.h) : Value{}},

          {"cvqa_step", step ? Value(step) : Value{}},
          {"cvqa_spacing_s", step ? Value(rate.seconds(step)) : Value{}},
          {"cvqa_intervals", step ? Value(count / step) : Value{}},
          {"cvqa_tail_frames", step ? Value(count % step) : Value{}},

          {"simplevqa_sampling", optional(r.simple_sampling)},
          {"simplevqa_step", simple_step ? Value(simple_step) : Value{}},
          {"simplevqa_window", simple_step ? Value(fipc::simple_window) : Value{}},
          {"simplevqa_spacing_s", simple_step && rate.num ? Value(rate.seconds(simple_step)) : Value{}},
          {"simplevqa_intervals", simple_step ? Value(count / simple_step) : Value{}},
          {"simplevqa_tail_frames", simple_step ? Value(count % simple_step) : Value{}},
      });

  out.metadata(
      "options",
      {
          {"selection", fipc::join(o.selections)},
          {"metrics", fipc::join(selected)},
          {"builtin_frame", o.builtin},

          {"device", o.device},
          {"threads", o.threads},
          {"preload", o.preload},
          {"duration_s", o.duration},

          {"vmaf_distance", o.vmaf_distance},
          {"cvvdp_display", o.cvvdp_display},
          {"cvqa_interval_s", o.cvqa_interval},
          {"simplevqa_step", o.simple_step.empty() ? "auto" : o.simple_step},

          {"qcs", o.qcs},
          {"qcs_enabled", r.qcs_enabled},
          {"qcs_ranges", optional(r.qcs_ranges)},

          {"roi",
           o.roi == Region::Full      ? "full"
           : o.roi == Region::Visible ? "visible"
                                      : "auto"},
          {"nr_sides", o.nr_sides_name()},
          {"export",
           o.export_format == Export::Json  ? "json"
           : o.export_format == Export::Csv ? "csv"
                                            : "both"},
      });

  out.metadata("worker", {{"protocol", optional(r.protocol)}, {"version", optional(r.version)}, {"build", optional(r.build)}});

  out.begin("inputs", false);
  out.metadata("left", input(left, a, r.left_source, r.left, r.left_key), "input");
  out.metadata("right", input(right, b, r.right_source, r.right, r.right_key), "input");
  out.end(false);

  out.begin("models", false);

  if (!r.cambi.version.empty()) {
    const auto& m = r.cambi;
    out.metadata(
        "cambi",
        {
            {"device", "cpu"},
            {"libvmaf", m.version},
            {"commit", m.commit},
            {"zimg", m.zimg},
            {"depth", m.depth},
            {"range", "limited"},
            {"lower_is_better", true},
        },
        "model");
  }

  const auto& v = r.vmaf;

  if (!v.model.empty()) {
    out.metadata(
        "vmaf",
        {
            {"id", v.model},
            {"sha256", v.sha256},
            {"device", "cpu"},
            {"libvmaf", v.version},
            {"commit", v.commit},
            {"zimg", v.zimg},
            {"depth", v.depth},
            {"chroma", "420"},
            {"color_ref", v.color_ref},
            {"color_dist", v.color_dist},
            {"hlg_to_pq_ref", r.left.transfer == "hlg"},
            {"hlg_to_pq_dist", r.right.transfer == "hlg"},
        },
        "model");
  }

  for (const auto& entry : r.models) {
    const auto& metric = entry.first;
    const auto& m = entry.second;

    if (metric == "cvvdp") {
      const bool pq = r.cvvdp_display == "standard_hdr_pq";

      out.metadata(
          metric,
          {
              {"display", r.cvvdp_display},
              {"revision", m.revision},
              {"device", m.device},
              {"warm", m.warm},
              {"fallback", m.fallback},
              {"hlg_to_pq_ref", pq && r.left.transfer == "hlg"},
              {"hlg_to_pq_dist", pq && r.right.transfer == "hlg"},
          },
          "model");
    } else if (metric == "hdr-chipqa") {
      const bool hlg = std::any_of(r.scores.begin(), r.scores.end(), [&](const Score& score) { return score.name == metric && score.unavailable.empty() && (score.side == "left" ? r.left : r.right).transfer == "hlg"; });

      out.metadata(
          metric,
          {
              {"revision", m.revision},
              {"device", m.device},
              {"svr_sha256", m.checkpoint},
              {"scaler_sha256", m.profile},
              {"warm", m.warm},
              {"experimental_hlg", hlg},
          },
          "model");
    } else {
      out.metadata(metric, model(m, metric), "model");
    }
  }

  out.end(false);
}

const char* value_status(bool perfect, const string& reason) {
  return !reason.empty() ? "unavailable" : perfect ? "positive-infinity" : "ok";
}

Value effective_transfer(const Result& r, const Score& s) {
  if (!s.effective.empty()) {
    return s.effective;
  }

  if (s.name == "cvvdp" && r.cvvdp_display == "standard_hdr_pq") {
    return "pq";
  }

  if (s.name == "vmaf" && !r.vmaf.model.empty()) {
    return fipc::effective_transfer(r.left);
  }

  if (!s.unavailable.empty()) {
    return {};
  }

  if (fipc::contract(s.name).reply == fipc::MetricContract::Clamped) {
    return "display-light";
  }

  return s.side == "right" ? r.right.transfer : r.left.transfer;
}

Fields summary(const Result& r, const Options& o, const Score& s) {
  const bool sequence = r.context.mode != Mode::Frame;
  const auto layout = fipc::contract(s.name).reply;
  const bool valid = s.unavailable.empty();
  const bool pooled_only = s.pooled_only();

  const bool trace = sequence && !pooled_only;
  const bool minimum = trace && !s.samples.empty();
  const bool applicable = sequence && s.supports_qcs();

  const bool qcs = applicable && o.qcs && valid && s.qcs_unavailable.empty() && s.samples.size() >= 2;

  const auto qcs_status = !applicable ? "not-applicable" : !o.qcs ? "disabled" : qcs ? "ok" : "unavailable";
  const auto qcs_reason = !applicable || !o.qcs || qcs ? Value{} : optional(s.qcs_unavailable.empty() ? s.unavailable : s.qcs_unavailable);

  const auto range = o.ranges.find(s.name);
  const auto bounds = range == o.ranges.end() ? fipc::default_bounds(s.name) : range->second;

  const auto loaded = r.models.find(s.name);
  const auto& device = loaded == r.models.end() ? r.device : loaded->second.device;
  const bool evaluated = valid || !s.samples.empty() || s.excluded || !s.qcs_unavailable.empty() || s.spatial_samples;

  return {
      {"metric", s.name},
      {"side", s.side.empty() ? "pair" : s.side},
      {"kind", s.kind(r.context.mode)},
      {"status", value_status(s.perfect, s.unavailable)},
      {"reason", optional(s.unavailable)},
      {"value", valid && !s.perfect ? Value(s.value) : Value{}},
      {"raw", valid && layout == fipc::MetricContract::Calibrated ? Value(s.raw) : Value{}},

      {"estimated_mos", !s.mos_method.empty() ? Value(s.estimated_mos) : Value{}},
      {"mos_height", s.mos_height ? Value(s.mos_height) : Value{}},
      {"mos_method", optional(s.mos_method)},
      {"mos_version", optional(s.mos_version)},
      {"mos_reason", optional(s.mos_unavailable)},

      {"device", evaluated ? optional(device) : Value{}},
      {"effective_transfer", effective_transfer(r, s)},
      {"pooling", sequence ? Value(s.pooling()) : Value{}},
      {"samples", pooled_only ? Value{} : Value(s.samples.size())},
      {"excluded", pooled_only ? Value{} : Value(s.excluded)},
      {"spatial_samples", layout == fipc::MetricContract::Windowed && evaluated ? Value(s.spatial_samples) : Value{}},

      {"minimum_status",
       !trace              ? "not-applicable"
       : !minimum          ? "unavailable"
       : s.minimum_perfect ? "positive-infinity"
                           : "ok"},
      {"minimum", minimum && !s.minimum_perfect ? Value(s.minimum) : Value{}},
      {"worst_index", minimum ? Value(s.worst_index) : Value{}},
      {"worst_pts_us", minimum ? timestamp(r.timeline.at(s.worst_index).pts) : Value{}},

      {"qcs_status", qcs_status},
      {"qcs_reason", qcs_reason},
      {"qcs", qcs ? Value(s.qcs) : Value{}},
      {"qcs_lower", applicable ? Value(bounds.first) : Value{}},
      {"qcs_upper", applicable ? Value(bounds.second) : Value{}},
      {"clamp", optional(s.clamp)},
  };
}

void samples(Report& out, const Result& r, const Score& s) {
  // Retain original indices for sparse midpoints, failed estimates and
  // delayed motion scores. Failures do not count as numerical samples.
  const bool calibrated = fipc::contract(s.name).reply == fipc::MetricContract::Calibrated;
  auto good = s.samples.begin();
  auto bad = s.failures.begin();

  while (good != s.samples.end() || bad != s.failures.end()) {
    const bool valid = bad == s.failures.end() || (good != s.samples.end() && good->index < bad->index);
    const auto index = valid ? good->index : bad->index;
    const auto reason = valid ? string{} : bad->reason;

    Fields row = timing(r, index);

    row.insert(
        row.end(),
        {
            {"metric", s.name},
            {"side", s.side.empty() ? "pair" : s.side},
            {"kind", s.kind(r.context.mode)},
            {"status", value_status(valid && good->perfect, reason)},
            {"reason", optional(reason)},
            {"value", valid && !good->perfect ? Value(good->value) : Value{}},
            {"raw", valid && calibrated ? Value(good->raw) : Value{}},
            {"effective_transfer", effective_transfer(r, s)},
        });

    out.row("sample", row);

    if (valid) {
      ++good;
    } else {
      ++bad;
    }
  }
}

}  // namespace

void write_export(pixvqa_ipc::Result& r, const Options& o, const std::atomic<bool>& interrupted, const std::function<bool()>& seal) {
  if (o.export_format == Export::Off || !r.id || interrupted) {
    return;
  }

  const auto left = basename_only(r.context.left_file), right = basename_only(r.context.right_file);
  const auto number = to_string(r.id);

  const auto base = stem(left, "left") + "_" + stem(right, "right") + "_metrics_" + string(number.size() < 4 ? 4 - number.size() : 0, '0') + number;

  for (int attempt = 1; attempt <= 10000 && !interrupted; ++attempt) {
    const auto id = attempt == 1 ? base : base + "_" + to_string(attempt);
    const auto json_name = id + ".json", csv_name = id + ".csv";
    ReportFile first, second;

    const auto occupied = [&] { return ReportFile::exists(json_name) || ReportFile::exists(csv_name); };

    // A common exclusive temporary name reserves both suffixes, even if a
    // concurrent invocation is only writing one of the two formats.
    if (occupied() || !first.create(id + ".part") || occupied()) {
      continue;
    }
    if (o.export_format == Export::Both && !second.create(csv_name + ".part")) {
      continue;
    }

    auto* json = o.export_format == Export::Csv ? nullptr : &first;
    auto* csv = o.export_format == Export::Json ? nullptr : json ? &second : &first;

    Report out(json, csv, r, id, interrupted);
    metadata(out, r, o, id, left, right);
    out.begin("timeline", true);

    for (size_t i = 0; i < r.timeline.size(); ++i) {
      out.row("pair", timing(r, i));
    }

    out.end(true);
    out.begin("summaries", true);

    for (const auto& score : r.scores) {
      out.row("summary", summary(r, o, score));
    }

    out.end(true);
    out.begin("samples", true);

    for (const auto& score : r.scores) {
      samples(out, r, score);
    }

    out.end(true);
    out.finish();
    first.finish();

    if (json && csv) {
      second.finish();
    }

    if (interrupted || !seal()) {
      return;
    }

    if (csv) {
      csv->publish(csv_name);
      r.files.push_back(csv_name);
    }

    if (json) {
      json->publish(json_name);
      r.files.push_back(json_name);
    }

    return;
  }

  if (!interrupted) {
    throw std::runtime_error("No unused report name for " + base);
  }
}

}  // namespace metrics
