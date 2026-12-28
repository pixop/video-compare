#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "hdr_luminance_histogram.h"
#include "hdr_scope_job.h"
#include "hdr_vectorscope.h"

namespace hdr_scope_job {

struct ChannelLayout {
  ScopeColorMode mode{ScopeColorMode::Luminance};
  int component{hdr_scope::kAllComponents};

  int count() const { return mode == ScopeColorMode::Luminance || component != hdr_scope::kAllComponents ? 1 : 3; }

  int index(int plot) const { return component == hdr_scope::kAllComponents ? plot : component; }
};

struct NativeHdrWaveformResult {
  bool ok{false};
  uint64_t epoch{0};
  uint64_t submit_seq{0};
  int64_t completed_at_us{0};
  std::string left_key;
  std::string right_key;

  ChannelLayout channels;
  std::vector<uint8_t> rgb;
  int width{0};
  int height{0};
  std::array<hdr_luminance_waveform::PaneStats, 2> stats{};
  std::array<AVColorTransferCharacteristic, 2> transfers{};
};

struct NativeHdrHistogramResult {
  bool ok{false};
  uint64_t epoch{0};
  uint64_t submit_seq{0};
  int64_t completed_at_us{0};
  std::string left_key;
  std::string right_key;

  int width{0};
  int height{0};
  float percent_axis_ceiling{100.0F};

  ChannelLayout channels;
  std::vector<hdr_luminance_histogram::HistogramData> histograms;
  AVColorTransferCharacteristic left_trc{AVCOL_TRC_UNSPECIFIED};
  AVColorTransferCharacteristic right_trc{AVCOL_TRC_UNSPECIFIED};
};

struct NativeHdrVectorscopeResult {
  bool ok{false};
  uint64_t epoch{0};
  uint64_t submit_seq{0};
  int64_t completed_at_us{0};
  std::string left_key;
  std::string right_key;

  std::unique_ptr<hdr_vectorscope::VectorscopeData> vectorscope_data;
};

struct NativeHdrScopeCompleted {
  NativeHdrWaveformResult waveform;
  NativeHdrHistogramResult histogram;
  NativeHdrVectorscopeResult vectorscope;
};

bool rasterize_native_hdr_waveform(const NativeHdrWaveformJob& job, NativeHdrWaveformResult& out);
bool rasterize_native_hdr_histogram(const NativeHdrWaveformJob& job, NativeHdrHistogramResult& out);
bool rasterize_native_hdr_vectorscope(const NativeHdrWaveformJob& job, NativeHdrVectorscopeResult& out);
void compute_native_hdr_scope_job(const NativeHdrWaveformJob& job, NativeHdrScopeCompleted& out);

}  // namespace hdr_scope_job