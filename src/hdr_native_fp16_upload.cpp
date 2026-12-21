#include "hdr_native_fp16_upload.h"
#include "hdr_difference.h"
#include "row_workers.h"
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

// Select the transfer and any SDR table on the display thread. Both sides
// of a split use the same white levels, so selecting the second table cannot
// invalidate the first one.
struct RowConverter {
  const AVFrame& frame;
  const UploadContext& ctx;
  hdr_color::HdrUploadRow convert = hdr_color::select_hdr_upload_row(frame.color_trc);
  const hdr_color::SdrUploadLut::Table* sdr_lut = convert || !ctx.sdr_lut ? nullptr : ctx.sdr_lut->select(frame.color_trc, frame.color_primaries, ctx.scrgb_content_white_nits, ctx.sdr_white_nits);

  void write(int x, int y, int width, uint16_t* output) const {
    const auto* input = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(y) * frame.linesize[0]) + x * 3;
    if (convert) {
      convert(input, output, width, ctx.scrgb_content_white_nits);
    } else if (sdr_lut) {
      hdr_color::SdrUploadLut::convert_row(input, output, width, *sdr_lut);
    } else {
      for (int i = 0; i < width; ++i, input += 3, output += 4) {
        const auto scrgb = hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(input[0], input[1], input[2], frame.color_trc, ctx.scrgb_content_white_nits, hdr_color::kHlgReferencePeakNits, ctx.sdr_white_nits, frame.color_primaries);
        output[0] = hdr_color::float_to_fp16(scrgb[0]);
        output[1] = hdr_color::float_to_fp16(scrgb[1]);
        output[2] = hdr_color::float_to_fp16(scrgb[2]);
        output[3] = 0x3c00U;
      }
    }
  }
};

void render_hdr_difference_region(const AVFrame& left, const AVFrame& right, uint16_t* output, const int out_pitch_bytes, const SDL_Rect& roi, const bool tight_roi_buffer, const UploadContext& ctx) {
  const auto left_trc = left.color_trc;
  const auto right_trc = right.color_trc;
  const hdr_difference::Settings settings{
      ctx.diff_mode,
      ctx.diff_luma_only,
      ctx.diff_mode == difference_view::Mode::LegacyAbs ? hdr_difference::kWhiteDeltaNits : hdr_difference::estimate_white_delta_nits(left, right, left_trc, right_trc, ctx.diff_luma_only, ctx.sdr_white_nits),
      ctx.sdr_white_nits,
      left.color_primaries,
      right.color_primaries,
  };
  require_workers(ctx).run_dynamic(
      roi.h,
      [&](const int start_row, const int end_row) {
        for (int row = start_row; row < end_row; ++row) {
          const int y = roi.y + row;
          const int dst_row = tight_roi_buffer ? row : y;
          const auto* l = reinterpret_cast<const uint16_t*>(left.data[0] + static_cast<ptrdiff_t>(y) * left.linesize[0]) + roi.x * 3;
          const auto* r = reinterpret_cast<const uint16_t*>(right.data[0] + static_cast<ptrdiff_t>(y) * right.linesize[0]) + roi.x * 3;
          auto* dst = output + static_cast<ptrdiff_t>(dst_row) * (out_pitch_bytes / static_cast<int>(sizeof(uint16_t))) + (tight_roi_buffer ? 0 : roi.x * 4);
          hdr_difference::write_row(l, r, dst, roi.w, left_trc, right_trc, settings);
        }
      },
      suggest_block_rows_by_bytes(roi.w, roi.h, sizeof(uint16_t), 3));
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

void convert_hdr_region(const AVFrame& frame, uint16_t* out_pixels, const int out_pitch_bytes, const SDL_Rect& roi, const bool tight_roi_buffer, const UploadContext& ctx, const AVFrame* subtract_from) {
  if (subtract_from) {
    render_hdr_difference_region(*subtract_from, frame, out_pixels, out_pitch_bytes, roi, tight_roi_buffer, ctx);
    return;
  }
  const RowConverter converter{frame, ctx};
  const int dst_x = tight_roi_buffer ? 0 : roi.x;
  const int dst_y = tight_roi_buffer ? 0 : roi.y;
  require_workers(ctx).run_dynamic(
      roi.h,
      [&](const int start_row, const int end_row) {
        for (int y = start_row; y < end_row; ++y) {
          auto* row = reinterpret_cast<uint8_t*>(out_pixels) + static_cast<ptrdiff_t>(dst_y + y) * out_pitch_bytes;
          converter.write(roi.x, roi.y + y, roi.w, reinterpret_cast<uint16_t*>(row) + dst_x * 4);
        }
      },
      suggest_block_rows_by_bytes(roi.w, roi.h, sizeof(uint16_t), 3));
}

void convert_split(const AVFrame& left, const AVFrame& right, int split_x, uint16_t* output, int pitch_bytes, const UploadContext& ctx, bool difference) {
  const int width = left.width;
  const int height = left.height;
  if (split_x <= 0 || split_x >= width || height <= 0 || width != right.width || height != right.height) {
    throw std::invalid_argument("HDR split requires matching canvases and two visible regions");
  }
  if (!output || pitch_bytes / 8 < width || pitch_bytes % sizeof(uint16_t) != 0) {
    throw std::invalid_argument("Invalid HDR split buffer or row pitch");
  }
  if (difference) {
    convert_hdr_region(left, output, pitch_bytes, {0, 0, split_x, height}, false, ctx);
    render_hdr_difference_region(left, right, output, pitch_bytes, {split_x, 0, width - split_x, height}, false, ctx);
    return;
  }
  const RowConverter prefix{left, ctx}, suffix{right, ctx};
  require_workers(ctx).run_dynamic(
      height,
      [&](int start_row, int end_row) {
        for (int y = start_row; y < end_row; ++y) {
          auto* row = output + static_cast<ptrdiff_t>(y) * (pitch_bytes / static_cast<int>(sizeof(uint16_t)));
          prefix.write(0, y, split_x, row);
          suffix.write(split_x, y, width - split_x, row + split_x * 4);
        }
      },
      suggest_block_rows_by_bytes(width, height, sizeof(uint16_t), 3));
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
  convert_hdr_region(frame, buffer, pitch, roi, tight_roi, ctx, subtract_from);
  const size_t element_offset = fp16_texture_element_offset(canvas_w, roi, tight_roi);
  UploadView view;
  view.buffer_base = buffer;
  view.upload_pixels = buffer + element_offset;
  view.pitch_bytes = pitch;
  view.element_offset = element_offset;
  return view;
}

}  // namespace hdr_native_fp16_upload