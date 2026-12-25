#pragma once
#include "hdr_scope_presentation.h"

std::string format_hdr_histogram_percent_tick(float percent);

class HdrHistogramPresentation final : public hdr_scope::Preview<hdr_scope_job::NativeHdrHistogramResult> {
 public:
  explicit HdrHistogramPresentation(const hdr_scope::HistogramOptions& options) : Preview("Histogram (HDR luminance)"), options_(options) {}

 private:
  void draw(hdr_scope::Canvas& canvas) override;
  hdr_scope::HistogramOptions options_;
};
