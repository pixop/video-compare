#pragma once

#include "difference_view.h"
#include "hdr_color.h"
#include "hdr_native_upload_staging.h"
#include <SDL3/SDL_rect.h>
#include <cstddef>
#include <cstdint>
#include <memory>

struct AVFrame;
class RowWorkers;

namespace hdr_native_fp16_upload {

// Fills untouched staging slots so offset-regression tests stay deterministic.
constexpr uint16_t kStagingUnsetSentinel = 0xBADDU;

struct StagingBuffer {
  std::unique_ptr<uint16_t[]> data;
  size_t capacity_elems{0};

  uint16_t* ensure(size_t staging_elements);
  void reset_dimensions();
  size_t capacity() const { return capacity_elems; }
};

struct UploadContext {
  float scrgb_content_white_nits{hdr_color::platform_scrgb_content_white_nits()};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  difference_view::Mode diff_mode{difference_view::Mode::AbsLinear};
  bool diff_luma_only{false};
  hdr_color::SdrUploadLut* sdr_lut{nullptr};
  RowWorkers* row_workers{nullptr};
};

struct UploadView {
  uint16_t* buffer_base{nullptr};
  uint16_t* upload_pixels{nullptr};
  int pitch_bytes{0};
  size_t element_offset{0};
};

void convert_hdr_region(const AVFrame& frame, uint16_t* out_pixels, int out_pitch_bytes, const SDL_Rect& roi, bool tight_roi_buffer, const UploadContext& ctx);

void render_hdr_difference_region(const AVFrame& left, const AVFrame& right, uint16_t* output, int out_pitch_bytes, const SDL_Rect& roi, bool tight_roi_buffer, const UploadContext& ctx);

// Production upload staging: grow-only buffer, conversion, SDL upload pointer/pitch.
UploadView stage_region(StagingBuffer& staging, int canvas_w, int canvas_h, const AVFrame& frame, const SDL_Rect& roi, bool tight_roi, const UploadContext& ctx,
                        const AVFrame* subtract_from = nullptr);

}  // namespace hdr_native_fp16_upload