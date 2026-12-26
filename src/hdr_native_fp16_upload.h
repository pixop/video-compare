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

struct StagingBuffer {
  std::unique_ptr<uint16_t[]> data;
  size_t capacity_elems{0};

  uint16_t* ensure(size_t staging_elements);
  void reset_dimensions();
  size_t capacity() const { return capacity_elems; }
};

enum class Pane { Left, Right };

struct UploadContext {
  float scrgb_content_white_nits{hdr_color::platform_scrgb_content_white_nits()};
  hdr_color::ReferencePair levels{};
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

// Arguments passed to SDL_UpdateTexture in native HDR upload (Display::update_texture boundary).
struct TextureUpload {
  SDL_Rect destination{};
  uint16_t* pixels{nullptr};
  int pitch_bytes{0};
};

// Fill an entire split view, including when SDL pads the destination rows.
void convert_split(const AVFrame& left, const AVFrame& right, int split_x, uint16_t* output, int pitch_bytes, const UploadContext& ctx, bool difference);

struct PreparedTextureUpload {
  UploadView staged;
  TextureUpload sdl;
};

// Staging conversion plus SDL upload arguments (Display::upload_native_hdr_video uses this).
PreparedTextureUpload prepare_texture_upload(StagingBuffer& staging, int canvas_w, int canvas_h, const AVFrame& frame, const SDL_Rect& roi, const SDL_Rect& texture_rect, bool tight_roi,
                                             const UploadContext& ctx, const AVFrame* subtract_from = nullptr, Pane pane = Pane::Left);

// A locked rectangle starts at its first pixel, even if its pitch includes padding.
void convert_hdr_region(const AVFrame& frame, uint16_t* out_pixels, int out_pitch_bytes, const SDL_Rect& roi, bool tight_roi_buffer, const UploadContext& ctx, const AVFrame* subtract_from = nullptr, Pane pane = Pane::Left);

// Production upload staging: grow-only buffer, conversion, SDL upload pointer/pitch.
UploadView stage_region(StagingBuffer& staging, int canvas_w, int canvas_h, const AVFrame& frame, const SDL_Rect& roi, bool tight_roi, const UploadContext& ctx,
                        const AVFrame* subtract_from = nullptr, Pane pane = Pane::Left);

}  // namespace hdr_native_fp16_upload