#include <algorithm>
#include <iostream>
#include <limits>
#include <stdexcept>
#include "fipc_fixture.h"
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

metrics::Options configured(const Names& names, const Names& settings, const Names& ranges, const Names& paths) {
  auto options = metrics::parse(names, settings, ranges, paths);
  options.validate(fixture::catalog());

  return options;
}

void invalid(const Names& selections, const Names& settings = {}, const Names& ranges = {}, const Names& paths = {}) {
  try {
    configured(selections, settings, ranges, paths);
  } catch (const std::logic_error&) {
    return;
  }

  throw std::runtime_error("invalid metric configuration accepted");
}
}  // namespace

int main() {
  const auto& catalog = fixture::catalog();
  const auto help = metrics::help(&catalog);

  for (const auto& entry : catalog.metrics) {
    expect(help.find(entry.first) != std::string::npos, "metric missing from help");
  }

  for (const auto& entry : catalog.options) {
    expect(help.find(entry.first + "=" + entry.second.initial) != std::string::npos, "option missing from help");
  }

  // An absent score limit includes the whole finite range, even with -Ofast.
  const double limit = std::numeric_limits<double>::max();
  const auto& unbounded = catalog.metrics.at("simplevqa");
  const auto& positive = catalog.metrics.at("psnr");

  expect(unbounded.accepts(-limit) && unbounded.accepts(limit), "unbounded score clipped");
  expect(!positive.accepts(-1) && positive.accepts(limit), "one-sided score range");

  const auto defaults = configured({}, {}, {}, {});
  expect(defaults.builtin && !defaults.external() && !defaults.preload, "built-in default");

  using metrics::Export;

  expect(defaults.export_format == Export::Off, "no implicit file writes");
  expect(configured({"auto"}, {"export=both"}, {}, {}).export_format == Export::Both, "paired export");
  expect(configured({"vmaf"}, {"export=csv"}, {}, {}).export_format == Export::Csv, "CSV export");
  expect(configured({"nr"}, {"export=csv", "device=cpu:export=json"}, {}, {}).export_format == Export::Json, "JSON override");
  expect(configured({"auto"}, {"export=both", "export=off"}, {}, {}).export_format == Export::Off, "disable export");

  expect(configured({"auto"}, {"vmaf-distance=5h"}, {}, {}).settings.at("vmaf-distance") == "5h", "VMAF distance");
  expect(configured({"vmaf"}, {"vmaf-distance=1.5h", "vmaf-distance=3h"}, {}, {}).settings.at("vmaf-distance") == "3h", "VMAF override");
  invalid({"vmaf"}, {"vmaf-distance=2h"});
  invalid({"psnr"}, {"vmaf-distance=3h"});

  invalid({"auto"}, {"export=on"});
  invalid({"auto"}, {"export=csv:export=json"});
  invalid({"builtin"}, {"export=both"});

  expect(!defaults.external(), "built-in metrics support a frame");
  expect(configured({"xpsnr,simplevqa,hdr-chipqa"}, {}, {}, {}).expand(catalog, false, false).empty(), "sequence-only selection");

  for (const char* list : {"auto", "all", "pu21", "nr", "psnr,hdr-chipqa", "nr,xpsnr", "cvvdp,simplevqa"}) {
    expect(!configured({list}, {}, {}, {}).expand(catalog, false, false).empty(), "frame metric or preset");
  }

  for (const std::string side : {"both", "left", "right"}) {
    expect(configured({"nr"}, {"nr-sides=" + side}, {}, {}).nr_sides_name() == side, "side name");
  }

  for (const char* name : {"cambi", "cvqa-hdr-nr", "simplevqa", "hdr-chipqa"}) {
    expect(catalog.metrics.at(name).independent(), "no-reference metric");
  }

  for (const char* name : {"xpsnr", "cvvdp", "vmaf"}) {
    expect(!catalog.metrics.at(name).independent(), "paired metric");
  }

  const auto automatic = configured({}, {}, {}, {"some directory/pixvqa"});
  expect(!automatic.builtin && automatic.expand(catalog, false, false) == Names{"psnr", "ssim", "msssim", "vmaf"}, "implicit auto");
  expect(automatic.expand(catalog, true, false) == Names{"pu21-psnr", "pu21-ssim", "pu21-msssim", "vmaf"}, "HDR auto");
  expect(!configured({"builtin"}, {}, {}, {"override"}).external(), "explicit built-in wins");

  const auto opts =
      configured({"psnr", "builtin,ssim,auto,nr,ssim"}, {"device=mps:threads=1:roi=full:preload=on", "device=cpu:duration=.125:cvqa-interval=2:nr-sides=right:threads=0"}, {"psnr=10:30,ssim=-1:1", "psnr=25:40"}, {"earlier", "later"});
  expect(opts.builtin && opts.expand(catalog, false, false) == Names{"ssim", "psnr", "msssim", "vmaf", "cvqa-hdr-nr"}, "ordered de-duplication");
  expect(opts.expand(catalog, false, true).back() == "simplevqa" && opts.expand(catalog, true, true).back() == "cvqa-hdr-nr", "sequence eligibility");
  expect(
      opts.executable == "later" && opts.device == "cpu" && !opts.threads && opts.roi == metrics::Region::Full && opts.preload && opts.duration == 0.125 && opts.settings.at("cvqa-interval") == "2" && opts.nr_sides == metrics::Sides::Right,
      "settings precedence");
  expect(opts.ranges.at("psnr").first == 25 && opts.ranges.at("ssim").first == -1, "range precedence");
  expect(configured({"simplevqa"}, {}, {}, {}).external(), "simplevqa without QCS ranges");

  const auto hdr = configured({"all,pu21"}, {}, {"xpsnr=20:45,pu21-psnr=30:50"}, {}).expand(catalog, true, true);
  expect_order(hdr, {"psnr", "ssim", "msssim", "pu21-psnr", "pu21-ssim", "pu21-msssim", "vmaf", "cvvdp", "cambi", "xpsnr", "hdr-chipqa", "cvqa-hdr-nr"});
  expect(std::count(hdr.begin(), hdr.end(), "pu21-psnr") == 1 && std::count(hdr.begin(), hdr.end(), "simplevqa") == 0, "HDR selection");

  const auto sdr = configured({"all"}, {}, {}, {}).expand(catalog, false, true);
  expect_order(sdr, {"psnr", "ssim", "msssim", "vmaf", "cvvdp", "cambi", "xpsnr", "hdr-chipqa", "cvqa-hdr-nr", "simplevqa"});
  expect(std::count(sdr.begin(), sdr.end(), "pu21-psnr") == 0, "SDR selection");

  const auto perceptual = configured({"cvvdp,hdr-chipqa"}, {"cvvdp-display=standard_hdr_pq"}, {"cvvdp=5:10"}, {});
  expect(perceptual.expand(catalog, true, false) == Names{"cvvdp", "hdr-chipqa"} && perceptual.settings.at("cvvdp-display") == "standard_hdr_pq", "perceptual metrics");
  expect(configured({"nr"}, {}, {}, {}).expand(catalog, true, true) == Names{"cvqa-hdr-nr"}, "nr stays lightweight");
  invalid({"cvvdp"}, {"cvvdp-display=pq"});
  invalid({"auto"}, {"cvvdp-display=standard_fhd"});

  const auto cambi = configured({"cambi"}, {"nr-sides=right"}, {}, {});
  expect(catalog.metrics.at("cambi").independent() && cambi.expand(catalog, true, false) == Names{"cambi"}, "independent CAMBI in all modes");
  invalid({"cambi"}, {}, {"cambi=0:10"});
  invalid({"all"}, {}, {"hdr-chipqa=0:10"});

  for (const char* value : {"", "auto,", ",auto", "psnr,,ssim", "unknown", "Auto", "builtin, vmaf"}) {
    invalid({value});
  }

  const auto sv = configured({"simplevqa"}, {"simplevqa-step=native"}, {"simplevqa=2.5:4"}, {});
  expect(sv.settings.at("simplevqa-step") == "native" && sv.ranges.at("simplevqa").first == 2.5, "native step and SimpleVQA bounds");
  expect(configured({"nr"}, {"simplevqa-step=32"}, {}, {}).settings.at("simplevqa-step") == "32", "fixed SimpleVQA");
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
           "cvqa-interval=inf",
           "cvqa-interval=1e999",

           "nr-sides=test",
           "duration=5:",
           "python=app",
           "qcs=on=off",
       }) {
    invalid({"auto,nr"}, {value});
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
