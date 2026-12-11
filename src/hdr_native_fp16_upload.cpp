#include "hdr_native_fp16_upload.h"
#include "hdr_difference.h"
#include "row_workers.h"
#include <array>
#include <stdexcept>

extern "C" {
#include <libavutil/frame.h>
}

namespace hdr_native_fp16_upload {
namespace {

RowWorkers& require_workers(const UploadContext& ctx) {
  if (ctx.row_workers == nullptr) {
    throw std::logic_error("hdr_native_fp16_upload requires UploadContext::row_workers");
  }
  return *ctx.row_workers;
}

}  // namespace

uint16_t* StagingBuffer::ensure(const size_t staging_elements) {
  if (!data || capacity_elems < staging_elements) {
    data.reset(new uint16_t[staging_elements]);
    capacity_elems = staging_elements;
  }
  return data.get();
}

void StagingBuffer::reset_dimensions() {
  data.reset();
  capacity_elems = 0;
}

void convert_hdr_region(const AVFrame& frame, uint16_t* out_pixels, const int out_pitch_bytes, const SDL_Rect& roi, const bool tight_roi_buffer, const UploadContext& ctx) {
  const auto trc = frame.color_trc;
  const auto primaries = frame.color_primaries;
  const float scrgb_white = ctx.scrgb_content_white_nits;
  const auto convert_row = hdr_color::select_hdr_upload_row(trc);
  const auto* sdr_lut = convert_row ? nullptr : (ctx.sdr_lut != nullptr ? ctx.sdr_lut->select(trc, primaries, scrgb_white, ctx.sdr_white_nits) : nullptr);
  require_workers(ctx).run_dynamic(
      roi.h,
      [=, &frame](const int start_row, const int end_row) {
        for (int y = start_row; y < end_row; ++y) {
          const int src_y = roi.y + y;
          const int dst_y = tight_roi_buffer ? y : src_y;
          const uint16_t* in_row = reinterpret_cast<const uint16_t*>(frame.data[0] + roi.x * 6 + frame.linesize[0] * src_y);
          const int dst_x_bytes = tight_roi_buffer ? 0 : roi.x * 8;
          uint16_t* out_row = reinterpret_cast<uint16_t*>(reinterpret_cast<uint8_t*>(out_pixels) + out_pitch_bytes * dst_y + dst_x_bytes);

          if (convert_row) {
            convert_row(in_row, out_row, roi.w, scrgb_white);
            continue;
          }
          if (sdr_lut) {
            hdr_color::SdrUploadLut::convert_row(in_row, out_row, roi.w, *sdr_lut);
            continue;
          }
          for (int x = 0; x < roi.w; ++x) {
            const std::array<float, 3> scrgb =
                hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(in_row[0], in_row[1], in_row[2], trc, scrgb_white, hdr_color::kHlgReferencePeakNits, ctx.sdr_white_nits, primaries);
            out_row[x * 4 + 0] = hdr_color::float_to_fp16(scrgb[0]);
            out_row[x * 4 + 1] = hdr_color::float_to_fp16(scrgb[1]);
            out_row[x * 4 + 2] = hdr_color::float_to_fp16(scrgb[2]);
            out_row[x * 4 + 3] = hdr_color::float_to_fp16(1.0F);
            in_row += 3;
          }
        }
      },
      suggest_block_rows_by_bytes(roi.w, roi.h, sizeof(uint16_t), 3));
}

void render_hdr_difference_region(const AVFrame& left, const AVFrame& right, uint16_t* output, const int out_pitch_bytes, const SDL_Rect& roi, const bool tight_roi_buffer,
                                  const UploadContext& ctx) {
  const auto left_trc = left.color_trc;
  const auto right_trc = right.color_trc;
  const hdr_difference::Settings settings{
      ctx.diff_mode, ctx.diff_luma_only,
      ctx.diff_mode == difference_view::Mode::LegacyAbs ? hdr_difference::kWhiteDeltaNits
                                                        : hdr_difference::estimate_white_delta_nits(left, right, left_trc, right_trc, ctx.diff_luma_only, ctx.sdr_white_nits),
      ctx.sdr_white_nits, left.color_primaries, right.color_primaries,
  };
  require_workers(ctx).run_dynamic(
      roi.h,
      [&](const int start_row, const int end_row) {
        for (int row = start_row; row < end_row; ++row) {
          const int y = roi.y + row;
          const int dst_row = tight_roi_buffer ? row : y;
          const auto* l = reinterpret_cast<const uint16_t*>(left.data[0] + y * left.linesize[0]) + roi.x * 3;
          const auto* r = reinterpret_cast<const uint16_t*>(right.data[0] + y * right.linesize[0]) + roi.x * 3;
          auto* dst = output + dst_row * (out_pitch_bytes / static_cast<int>(sizeof(uint16_t))) + (tight_roi_buffer ? 0 : roi.x * 4);
          hdr_difference::write_row(l, r, dst, roi.w, left_trc, right_trc, settings);
        }
      },
      suggest_block_rows_by_bytes(roi.w, roi.h, sizeof(uint16_t), 3));
}

PreparedTextureUpload prepare_texture_upload(StagingBuffer& staging, const int canvas_w, const int canvas_h, const AVFrame& frame, const SDL_Rect& roi, const SDL_Rect& texture_rect,
                                             const bool tight_roi, const UploadContext& ctx, const AVFrame* subtract_from) {
  PreparedTextureUpload prepared;
  prepared.staged = stage_region(staging, canvas_w, canvas_h, frame, roi, tight_roi, ctx, subtract_from);
  prepared.sdl.destination = texture_rect;
  prepared.sdl.pixels = prepared.staged.upload_pixels;
  prepared.sdl.pitch_bytes = prepared.staged.pitch_bytes;
  return prepared;
}

UploadView stage_region(StagingBuffer& staging, const int canvas_w, const int canvas_h, const AVFrame& frame, const SDL_Rect& roi, const bool tight_roi, const UploadContext& ctx,
                        const AVFrame* subtract_from) {
  using hdr_native_upload_staging::fp16_staging_element_count;
  using hdr_native_upload_staging::fp16_staging_pitch_bytes;
  using hdr_native_upload_staging::fp16_texture_element_offset;
  const size_t staging_elements = fp16_staging_element_count(canvas_w, canvas_h, roi, tight_roi);
  auto* buffer = staging.ensure(staging_elements);
  const int pitch = fp16_staging_pitch_bytes(canvas_w, roi, tight_roi);
  if (subtract_from != nullptr) {
    render_hdr_difference_region(*subtract_from, frame, buffer, pitch, roi, tight_roi, ctx);
  } else {
    convert_hdr_region(frame, buffer, pitch, roi, tight_roi, ctx);
  }
  const size_t element_offset = fp16_texture_element_offset(canvas_w, roi, tight_roi);
  UploadView view;
  view.buffer_base = buffer;
  view.upload_pixels = buffer + element_offset;
  view.pitch_bytes = pitch;
  view.element_offset = element_offset;
  return view;
}

}  // namespace hdr_native_fp16_upload