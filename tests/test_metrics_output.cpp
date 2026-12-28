#include <iostream>
#include <stdexcept>
#include "metrics_output.h"
#include "pixvqa_client.h"

namespace {
using namespace pixvqa_ipc;

void expect(bool ok, const std::string& message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void contains(const std::string& output, const std::string& text) {
  expect(output.find(text) != std::string::npos, "Expected '" + text + "' in " + output);
}

void frame() {
  Result result;
  result.id = 42;
  result.first.left_pts = 120000;
  result.first.right_pts = 80000;
  result.scores = {{"psnr", 0, true}, {"ssim", 0.987654}, {"vmaf", 89.331}};

  const auto options = metrics::parse({"auto"}, {}, {}, {});
  const auto text = metrics::console_report(result, options, false);

  expect(text == "PixVQA: [00:00:00.120|00:00:00.080] PSNR(inf), SSIM(0.98765), VMAF(89.33) (estimate)", text);
  contains(metrics::console_report(result, metrics::parse({"builtin,vmaf"}, {}, {}, {}), false), "(estimate, left reference)");

  const auto verbose = metrics::console_report(result, options, true);
  contains(verbose, "PixVQA #42 reference=");
  contains(verbose, "left-pts-us=120000");

  result.context.swapped = true;
  result.context.region = {8, 8, 400, 200};
  result.canvas = {1920, 1080};
  result.left.active = result.right.active = {0, 0, 1920, 1080};
  result.scores.back().unavailable = "vmaf-needs-1080p-or-2160p";

  const auto crop = metrics::console_report(result, options, false);
  contains(crop, "[swapped] PSNR(inf)");
  contains(crop, "SSIM(0.98765)  (8,8)-(407,207)");
  contains(crop, "Try --metrics-options roi=full");
  contains(metrics::result_message(result, options), "VMAF requires 1920x1080 or 3840x2160");
  contains(metrics::result_message(result, options), "PSNR inf  |  SSIM 0.98765");

  result.left.active.w = 800;
  expect(metrics::console_report(result, options, false).find("roi=full") == std::string::npos, "misleading crop advice");
}

void sequence() {
  Result result;
  result.context.mode = Mode::Buffer;
  result.timeline.resize(64);
  result.span_us = 2560000;
  result.context.rate = {25, 1, 1000};

  metrics::Options options;
  Score vmaf{"vmaf", 98.34};
  vmaf.qcs = 94.58;

  Score cvqa{"cvqa-hdr-nr", 8.89};
  cvqa.side = "left";
  cvqa.effective = "pq";
  cvqa.mos_method = "anchor";
  cvqa.mos_height = 1080;
  cvqa.estimated_mos = 3.78;
  cvqa.qcs = 86;

  Score simple{"simplevqa", 3.56};
  simple.side = "right";
  simple.windows = true;
  simple.samples = {{0, 3.4}, {32, 3.72}};
  simple.qcs = 90;

  result.simple.fixed = true;
  result.scores = {vmaf, cvqa, simple};
  result.left.transfer = "hlg";
  result.left.peak = 1000;

  const auto text = metrics::console_report(result, options, false);
  contains(metrics::result_message(result, options), "Left  CVQA est. MOS 3.78");
  contains(text, "64 frames (2.56 s)");
  contains(text, "VMAF(98.34), QCS(94.6%)");
  contains(text, "Left   CVQA-HDR-NR(8.89), est. MOS(3.78), QCS(86.0%) [HLG → PQ, 1000 nits]");
  contains(text, "Right  SimpleVQA(3.56), QCS(90.0%)  Predictions(3.40, 3.72)");
  expect(text.find('=') == std::string::npos && text.find('#') == std::string::npos, text);
  contains(metrics::console_report(result, options, true), "sample metric=simplevqa side=right index=32");

  result.files = {"result.csv", "result.json"};
  options.export_format = metrics::Export::Both;
  contains(metrics::result_message(result, options), "CSV and JSON saved");

  result.export_error = "write failed";
  contains(metrics::result_message(result, options), "Could not save");

  result.export_error.clear();
  result.context.mode = Mode::Capture;
  result.short_eof = true;

  contains(metrics::console_report(result, options, false), "capture ended early");

  result.scores = {simple};
  result.scores.front().qcs_unavailable = "need-two-samples";
  contains(metrics::console_report(result, options, false), "QCS needs 64 frames");

  result.short_eof = false;
  contains(metrics::result_message(result, options), "SimpleVQA QCS needs 64 frames");

  options.qcs = false;
  expect(metrics::console_report(result, options, false).find("QCS") == std::string::npos, "QCS disabled");
}

void perceptual() {
  Result result;
  result.scores = {{"cvvdp", 8.746}};
  result.left.transfer = result.right.transfer = "hlg";
  result.cvvdp_display = "standard_hdr_hlg";

  metrics::Options options;

  const auto text = metrics::console_report(result, options, false);
  contains(text, "ColorVideoVDP(8.75 JOD)");
  expect(text.find("PQ") == std::string::npos, "false HLG conversion");

  const auto message = metrics::result_message(result, options);
  contains(message, "ColorVideoVDP 8.75 JOD");
  expect(message.find("estimate") == std::string::npos, "image score is a native prediction");

  result.cvvdp_display = "standard_hdr_pq";
  contains(metrics::console_report(result, options, false), "HLG → PQ");

  // A deferred trace can fail after the worker confirmed the input transfer.
  result.scores.front().unavailable = "irregular-cadence";
  expect(result.effective_transfer(result.scores.front()) == "pq", "lost confirmed display on failed trace");
  result.cvvdp_display.clear();
  expect(result.effective_transfer(result.scores.front()).empty(), "inferred display for skipped metric");

  result.context.mode = Mode::Capture;
  result.timeline.resize(6);
  result.scores = {{"hdr-chipqa", 115.838}};
  result.scores.front().side = "left";

  const auto pooled = metrics::console_report(result, options, false);
  contains(pooled, "HDR-ChipQA(115.84) [experimental HLG]");
  contains(metrics::result_message(result, options), "experimental HLG");
  expect(pooled.find("QCS") == std::string::npos, "no artificial HDR-ChipQA samples");

  result.scores.front().side = "right";
  result.right.transfer = "pq";
  expect(metrics::result_message(result, options).find("experimental") == std::string::npos, "experimental status leaked across sides");
  expect(metrics::console_report(result, options, true).find("experimental") == std::string::npos, "wrong transfer in diagnostics");

  result.models["hdr-chipqa"].device = "cpu";
  result.models["hdr-chipqa"].warm = true;

  contains(metrics::preload_message(result, true), "hdr-chipqa-device=cpu");
  contains(metrics::console_report(result, options, true), "hdr-chipqa-load=warm");

  result.models["simplevqa"].device = "mps";
  result.models["cvqa-hdr-nr"].device = "cuda";

  const auto devices = metrics::preload_message(result, true);
  contains(devices, "hdr-chipqa-device=cpu");
  contains(devices, "simplevqa-device=mps");
  contains(devices, "cvqa-device=cuda");

  result.models["hdr-chipqa"].unavailable = "hdr-chipqa-not-configured";
  contains(metrics::preload_message(result, false), "HDR-ChipQA");

  result.models["cvvdp"].unavailable = "missing-runtime";
  contains(metrics::preload_message(result, false), "ColorVideoVDP");
}

void banding() {
  Result result;
  result.scores = {{"cambi", 1.75}};

  auto& score = result.scores.front();
  score.side = "left";
  score.effective = "pq";

  result.left.transfer = "hlg";

  const auto options = metrics::parse({"cambi"}, {}, {}, {});
  contains(metrics::console_report(result, options, false), "Left   CAMBI(1.75) [HLG → PQ, 1000 nits]");
  expect(metrics::result_message(result, options).find("estimate") == std::string::npos, "CAMBI is a frame score");

  result.context.mode = Mode::Buffer;
  result.timeline.resize(2);

  score.samples = {{0, 1.0}, {1, 2.5}};
  score.minimum = 1.0;
  score.worst_index = 1;

  const auto verbose = metrics::console_report(result, options, true);
  contains(verbose, "min=1 max=2.5 worst-index=1");
  expect(verbose.find("QCS") == std::string::npos && verbose.find("cvqa-interval") == std::string::npos && metrics::console_report(result, options, false).find("QCS") == std::string::npos, "unexpected CAMBI QCS");

  score.unavailable = "cambi-needs-216x216";
  contains(metrics::result_message(result, options), "CAMBI needs at least 216x216 pixels");
}

void errors() {
  Result result;
  result.context.mode = Mode::Buffer;
  result.context.rate = {25, 1, 1000};
  result.scores = {{"simplevqa", 0, false, "need-32-frames"}, {"simplevqa", 0, false, "need-32-frames"}};
  result.scores[0].side = "left";
  result.scores[1].side = "right";

  metrics::Options options;

  const auto text = metrics::console_report(result, options, false);
  contains(text, "SimpleVQA needs 32 frames");
  expect(text.find("SimpleVQA") == text.rfind("SimpleVQA"), "duplicate failure");

  result.scores = {{"cvqa-hdr-nr", 0, false, "need-two-complete-intervals"}};
  contains(metrics::result_message(result, options), "needs 50 frames");

  result.scores.front().unavailable = "new-worker-error";
  contains(metrics::console_report(result, options, false), "use -v");
  contains(metrics::console_report(result, options, true), "new-worker-error");

  result.models["cvqa-hdr-nr"].unavailable = "cvqa-not-configured";
  expect(metrics::preload_message(result, false) == "CVQA-HDR-NR is not configured in PixVQA\n", "model setup message");
  contains(metrics::preload_message(result, true), "cvqa-not-configured");

  contains(metrics::failure_message(ErrorCode::NotFound), "--pixvqa");
  contains(metrics::failure_message(ErrorCode::Launch), "--pixvqa");
  contains(metrics::failure_message(ErrorCode::IncompatibleWorker), "Incompatible PixVQA version");
  contains(metrics::failure_message(ErrorCode::Timeout), "timed out");
  contains(metrics::failure_message(ErrorCode::WorkerStopped), "stopped unexpectedly");

  contains(metrics::failure_message(ErrorCode::SnapshotTooLarge), "Alt+M");
  contains(metrics::failure_message(ErrorCode::ReferenceColor), "left video");
  contains(metrics::failure_message(ErrorCode::TestColor), "right video");
  contains(metrics::failure_message(ErrorCode::Other), "-v");
}
}  // namespace

int main() {
  try {
    frame();
    sequence();
    perceptual();
    banding();
    errors();

    std::cout << "PASS PixVQA console and display messages\n";
  } catch (const std::exception& e) {
    std::cerr << "FAIL " << e.what() << '\n';
    return 1;
  }
}
