#pragma once

#include "conversion_geometry.h"
#include "hdr_color.h"
#include "hdr_scope_options.h"
#include <cstdint>
#include <string>

extern "C" {
#include <libavutil/frame.h>
}

namespace hdr_scope_job {

constexpr uint8_t kNativeHdrOutputWaveform = 1u;
constexpr uint8_t kNativeHdrOutputHistogram = 2u;
constexpr uint8_t kNativeHdrOutputVectorscope = 4u;

struct FrameRef {
  AVFrame* frame{nullptr};

  bool adopt_ref(const AVFrame* src);
  void clear();
  ~FrameRef();

  FrameRef() = default;
  FrameRef(FrameRef&& other) noexcept;
  FrameRef& operator=(FrameRef&& other) noexcept;
  FrameRef(const FrameRef&) = delete;
  FrameRef& operator=(const FrameRef&) = delete;
};

struct NativeHdrWaveformJob {
  uint64_t epoch{0};
  uint64_t submit_seq{0};
  std::string left_key;
  std::string right_key;
  int roi_x{0};
  int roi_y{0};
  int roi_w{0};
  int roi_h{0};
  ConversionFit fit{ConversionFit::Stretch};
  int left_content_w{0};
  int left_content_h{0};
  int right_content_w{0};
  int right_content_h{0};
  int pane_width{0};
  int pane_height{0};
  uint8_t output_mask{0};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  hdr_scope::WaveformOptions waveform_options;
  int histogram_max_nits{hdr_scope::kMaxNits};
  FrameRef left;
  FrameRef right;
};

// Replace pending with newest; returns false if frames could not be retained.
bool fill_frame_refs(NativeHdrWaveformJob& job, const AVFrame* left, const AVFrame* right);

bool job_roi_valid(const NativeHdrWaveformJob& job);

inline bool should_publish_native_hdr_result(const uint64_t job_epoch, const uint64_t live_epoch, const bool raster_ok) {
  return raster_ok && job_epoch != 0 && job_epoch == live_epoch;
}

}  // namespace hdr_scope_job