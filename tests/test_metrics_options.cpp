#include <algorithm>
#include <iostream>
#include <stdexcept>
#include "metrics_options.h"

namespace {
using Names = std::vector<std::string>;

void expect(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void expect_order(const Names& selected, const Names& expected) {
  // Allow the contract to grow without changing the order of existing metrics.
  auto next = selected.begin();

  for (const auto& name : expected) {
    next = std::find(next, selected.end(), name);
    expect(next != selected.end(), "missing metric or wrong report order");
    ++next;
  }
}

void invalid(const Names& selections, const Names& settings = {}, const Names& ranges = {}, const Names& paths = {}) {
  try {
    metrics::parse(selections, settings, ranges, paths);
  } catch (const std::logic_error&) {
    return;
  }

  throw std::runtime_error("invalid metric configuration accepted");
}
}  // namespace

int main() {
  using metrics::parse;

  const auto defaults = parse({}, {}, {}, {});
  expect(defaults.builtin && !defaults.external() && !defaults.preload, "built-in default");

  using metrics::Export;

  expect(defaults.export_format == Export::Off, "no implicit file writes");
  expect(parse({"auto"}, {"export=both"}, {}, {}).export_format == Export::Both, "paired export");
  expect(parse({"vmaf"}, {"export=csv"}, {}, {}).export_format == Export::Csv, "CSV export");
  expect(parse({"nr"}, {"export=csv", "device=cpu:export=json"}, {}, {}).export_format == Export::Json, "JSON override");
  expect(parse({"auto"}, {"export=both", "export=off"}, {}, {}).export_format == Export::Off, "disable export");

  expect(parse({"auto"}, {"vmaf-distance=5h"}, {}, {}).vmaf_distance == "5h", "VMAF distance");
  expect(parse({"vmaf"}, {"vmaf-distance=1.5h", "vmaf-distance=3h"}, {}, {}).vmaf_distance == "3h", "VMAF override");
  invalid({"vmaf"}, {"vmaf-distance=2h"});
  invalid({"psnr"}, {"vmaf-distance=3h"});

  invalid({"auto"}, {"export=on"});
  invalid({"auto"}, {"export=csv:export=json"});
  invalid({"builtin"}, {"export=both"});

  expect(!defaults.requires_sequence(), "built-in metrics support a frame");
  expect(parse({"xpsnr,simplevqa,hdr-chipqa"}, {}, {}, {}).requires_sequence(), "sequence-only selection");

  for (const char* list : {"auto", "all", "pu21", "nr", "psnr,hdr-chipqa", "nr,xpsnr", "cvvdp,simplevqa"}) {
    expect(!parse({list}, {}, {}, {}).requires_sequence(), "frame metric or preset");
  }

  for (const std::string side : {"both", "left", "right"}) {
    expect(parse({"nr"}, {"nr-sides=" + side}, {}, {}).nr_sides_name() == side, "side name");
  }

  for (const char* name : {"cambi", "cvqa-hdr-nr", "simplevqa", "hdr-chipqa"}) {
    expect(metrics::is_no_reference(name), "no-reference metric");
  }

  for (const char* name : {"xpsnr", "cvvdp", "vmaf"}) {
    expect(!metrics::is_no_reference(name), "paired metric");
  }

  const auto automatic = parse({}, {}, {}, {"some directory/pixvqa"});
  expect(!automatic.builtin && automatic.expand(false, false) == Names{"psnr", "ssim", "msssim", "vmaf"}, "implicit auto");
  expect(automatic.expand(true, false) == Names{"pu21-psnr", "pu21-ssim", "pu21-msssim", "vmaf"}, "HDR auto");
  expect(!parse({"builtin"}, {}, {}, {"override"}).external(), "explicit built-in wins");

  const auto opts =
      parse({"psnr", "builtin,ssim,auto,nr,ssim"}, {"device=mps:threads=1:roi=full:preload=on", "device=cpu:duration=.125:cvqa-interval=2:nr-sides=right:threads=0"}, {"psnr=10:30,ssim=-1:1", "psnr=25:40"}, {"earlier", "later"});
  expect(opts.builtin && opts.expand(false, false) == Names{"ssim", "psnr", "msssim", "vmaf", "cvqa-hdr-nr"}, "ordered de-duplication");
  expect(opts.expand(false, true).back() == "simplevqa" && opts.expand(true, true).back() == "cvqa-hdr-nr", "sequence eligibility");
  expect(
      opts.executable == "later" && opts.device == "cpu" && !opts.threads && opts.roi == metrics::Region::Full && opts.preload && opts.duration == 0.125 && opts.cvqa_interval == 2 && opts.nr_sides == metrics::Sides::Right,
      "settings precedence");
  expect(opts.ranges.at("psnr").first == 25 && opts.ranges.at("ssim").first == -1, "range precedence");
  expect(parse({"simplevqa"}, {}, {}, {}).external(), "simplevqa without QCS ranges");

  const auto hdr = parse({"all,pu21"}, {}, {"xpsnr=20:45,pu21-psnr=30:50"}, {}).expand(true, true);
  expect_order(hdr, {"psnr", "ssim", "msssim", "pu21-psnr", "pu21-ssim", "pu21-msssim", "vmaf", "cvvdp", "cambi", "xpsnr", "hdr-chipqa", "cvqa-hdr-nr"});
  expect(std::count(hdr.begin(), hdr.end(), "pu21-psnr") == 1 && std::count(hdr.begin(), hdr.end(), "simplevqa") == 0, "HDR selection");

  const auto sdr = parse({"all"}, {}, {}, {}).expand(false, true);
  expect_order(sdr, {"psnr", "ssim", "msssim", "vmaf", "cvvdp", "cambi", "xpsnr", "hdr-chipqa", "cvqa-hdr-nr", "simplevqa"});
  expect(std::count(sdr.begin(), sdr.end(), "pu21-psnr") == 0, "SDR selection");

  const auto perceptual = parse({"cvvdp,hdr-chipqa"}, {"cvvdp-display=standard_hdr_pq"}, {"cvvdp=5:10"}, {});
  expect(perceptual.sequence_nr() && !perceptual.frame_nr() && perceptual.cvvdp_display == "standard_hdr_pq", "perceptual metrics");
  expect(parse({"nr"}, {}, {}, {}).expand(true, true) == Names{"cvqa-hdr-nr"}, "nr stays lightweight");
  invalid({"cvvdp"}, {"cvvdp-display=pq"});
  invalid({"auto"}, {"cvvdp-display=standard_fhd"});

  const auto cambi = parse({"cambi"}, {"nr-sides=right"}, {}, {});
  expect(!cambi.requires_sequence() && cambi.sequence_nr() && cambi.frame_nr() && cambi.expand(true, false) == Names{"cambi"}, "independent CAMBI in all modes");
  invalid({"cambi"}, {}, {"cambi=0:10"});
  invalid({"all"}, {}, {"hdr-chipqa=0:10"});

  for (const char* value : {"", "auto,", ",auto", "psnr,,ssim", "unknown", "Auto", "builtin, vmaf"}) {
    invalid({value});
  }

  const auto sv = parse({"simplevqa"}, {"simplevqa-step=native"}, {"simplevqa=2.5:4"}, {});
  expect(sv.simple_step == "native" && sv.ranges.at("simplevqa").first == 2.5, "native step and SimpleVQA bounds");
  expect(parse({"nr"}, {"simplevqa-step=32"}, {}, {}).simple_step == "32", "fixed SimpleVQA");
  invalid({"cvqa-hdr-nr"}, {}, {"simplevqa=1:5"});

  for (const char* value : {
           "",
           "simplevqa-step=16",
           "simplevqa-step=1.0",

           "threads=257",
           "threads=-1",
           "threads=",

           "device=both",
           "qcs=1",
           "roi=left",
           "preload=auto",
           "device=cpu:device=cuda",

           "duration=NaN",
           "duration=0",
           "duration=1e999",
           "duration=inf",
           "duration=0x1",
           "cvqa-interval=-1",

           "nr-sides=test",
           "duration=5:",
           "python=app",
           "qcs=on=off",
       }) {
    invalid({"auto"}, {value});
  }

  for (const char* value : {
           "",
           "vmaf=3:3",
           "psnr=3:1",
           "ssim=0:nan",

           "psnr=1:2:3",
           "psnr=1:",
           "psnr=:1",
           "ssim=-inf:1",

           "psnr=1:2,psnr=2:3",
           "simplevqa=5:5",
           "nr=1:2",
           "blah=0:1",
       }) {
    invalid({"all"}, {}, {value});
  }

  invalid({"psnr"}, {"qcs=off"}, {"psnr=0:1"});
  invalid({"psnr"}, {}, {"ssim=0:1"});
  invalid({}, {}, {}, {""});

  std::cout << "PASS metrics options" << std::endl;
}
