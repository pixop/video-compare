#include "display.h"
#include <iostream>
extern "C" {
#include <libavutil/intreadwrite.h>
}
#include "ffmpeg.h"
#include "frame_metadata.h"
#include "hdr_difference.h"
#include "hdr_luminance_metrics.h"
#include "hdr_native_upload_staging.h"
#include "string_utils.h"

namespace {
const auto frame_deleter = [](AVFrame* frame) { av_frame_free(&frame); };
using AVFramePtr = std::unique_ptr<AVFrame, decltype(frame_deleter)>;
}  // namespace

AVFrame* Display::capture_native_hdr_screenshot() {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(SDL_RenderReadPixels(renderer_, nullptr), SDL_DestroySurface);
  if (!surface) {
    throw std::runtime_error(std::string("SDL framebuffer readback failed: ") + SDL_GetError());
  }
  if (surface->format != SDL_PIXELFORMAT_RGBA64_FLOAT) {
    throw std::runtime_error(std::string("Expected an RGBA16F framebuffer, got ") + SDL_GetPixelFormatName(surface->format));
  }

  AVFramePtr frame(av_frame_alloc(), frame_deleter);
  if (!frame) {
    throw std::runtime_error("Could not allocate the HDR screenshot frame");
  }
  frame->format = AV_PIX_FMT_RGB48LE;
  frame->width = surface->w;
  frame->height = surface->h;
  frame->color_primaries = AVCOL_PRI_BT2020;
  frame->color_trc = AVCOL_TRC_SMPTE2084;
  frame->colorspace = AVCOL_SPC_RGB;
  frame->color_range = AVCOL_RANGE_JPEG;
  if (av_frame_get_buffer(frame.get(), 0) < 0) {
    throw std::runtime_error("Could not allocate HDR screenshot pixels");
  }

  for (int y = 0; y < surface->h; ++y) {
    const auto* in = static_cast<const uint8_t*>(surface->pixels) + static_cast<ptrdiff_t>(y) * surface->pitch;
    auto* out = frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0];
    for (int x = 0; x < surface->w; ++x, in += 8, out += 6) {
      const auto pq = hdr_color::scrgb_fp16_to_pq_rgb48(AV_RN16(in), AV_RN16(in + 2), AV_RN16(in + 4), scrgb_content_white_nits_);
      AV_WL16(out, pq[0]);
      AV_WL16(out + 2, pq[1]);
      AV_WL16(out + 4, pq[2]);
    }
  }
  return frame.release();
}

void Display::upload_native_hdr_region(const AVFrame& frame, const SDL_Rect& roi, const SDL_Rect& texture_rect, const AVFrame* subtract_from) {
  using hdr_native_upload_staging::fp16_staging_pitch_bytes;
  using hdr_native_upload_staging::fp16_texture_element_offset;
  using hdr_native_upload_staging::kFp16RgbaChannels;
  using hdr_native_upload_staging::roi_tight_staging_enabled;
  const bool tight_roi = roi_tight_staging_enabled();
  const size_t staging_elements = hdr_native_upload_staging::fp16_staging_element_count(video_width_, video_height_, roi, tight_roi);
  if (!hdr_upload_buffer_ || hdr_upload_buffer_capacity_ < staging_elements) {
    hdr_upload_buffer_.reset(new uint16_t[staging_elements]);
    hdr_upload_buffer_capacity_ = staging_elements;
  }
  auto* buffer = hdr_upload_buffer_.get();
  const int pitch = fp16_staging_pitch_bytes(video_width_, roi, tight_roi);
  if (subtract_from) {
    render_hdr_difference_region(*subtract_from, frame, buffer, pitch, roi, tight_roi);
  } else {
    convert_hdr_region(frame, buffer, pitch, roi, tight_roi);
  }
  const auto element_offset = fp16_texture_element_offset(video_width_, roi, tight_roi);
  update_texture(&texture_rect, buffer + element_offset, pitch, subtract_from ? "update (native HDR difference)" : "update (native HDR scRGB)");
}

void Display::convert_hdr_region(const AVFrame& frame, uint16_t* out_pixels, const int out_pitch_bytes, const SDL_Rect& roi, const bool tight_roi_buffer) {
  const auto trc = frame.color_trc;
  const auto primaries = frame.color_primaries;
  const float scrgb_white = scrgb_content_white_nits_;
  const auto convert_row = hdr_color::select_hdr_upload_row(trc);
  const auto* sdr_lut = convert_row ? nullptr : sdr_hdr_upload_lut_.select(trc, primaries, scrgb_white, sdr_white_nits_);
  row_workers_.run_dynamic(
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
            const std::array<float, 3> scrgb = hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(in_row[0], in_row[1], in_row[2], trc, scrgb_white, hdr_color::kHlgReferencePeakNits, sdr_white_nits_, primaries);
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

void Display::render_hdr_difference_region(const AVFrame& left, const AVFrame& right, uint16_t* output, const int out_pitch_bytes, const SDL_Rect& roi, const bool tight_roi_buffer) {
  const auto left_trc = left.color_trc;
  const auto right_trc = right.color_trc;
  const hdr_difference::Settings settings{
      diff_mode_, diff_luma_only_,
      diff_mode_ == DiffMode::LegacyAbs ? hdr_difference::kWhiteDeltaNits : hdr_difference::estimate_white_delta_nits(left, right, left_trc, right_trc, diff_luma_only_, sdr_white_nits_),
      sdr_white_nits_, left.color_primaries, right.color_primaries,
  };
  row_workers_.run_dynamic(
      roi.h,
      [&](const int start_row, const int end_row) {
        for (int row = start_row; row < end_row; ++row) {
          const int y = roi.y + row;
          const int dst_row = tight_roi_buffer ? row : y;
          const auto* l = reinterpret_cast<const uint16_t*>(left.data[0] + y * left.linesize[0]) + roi.x * 3;
          const auto* r = reinterpret_cast<const uint16_t*>(right.data[0] + y * right.linesize[0]) + roi.x * 3;
          auto* dst = output + dst_row * (out_pitch_bytes / sizeof(uint16_t)) + (tight_roi_buffer ? 0 : roi.x * 4);
          hdr_difference::write_row(l, r, dst, roi.w, left_trc, right_trc, settings);
        }
      },
      suggest_block_rows_by_bytes(roi.w, roi.h, sizeof(uint16_t), 3));
}

static std::string format_native_hdr_pixel(const AVFrame* frame, const int x, const int y, const float sdr_white_nits, hdr_color::HdrRgb48PixelPhotometry& photometry_out) {
  if (frame->format != AV_PIX_FMT_RGB48LE) {
    photometry_out = {};
    return "RGB48(post-conv n/a)";
  }

  const auto* rgb48 = reinterpret_cast<const uint16_t*>(frame->data[0] + y * frame->linesize[0]) + x * 3;
  const AVColorTransferCharacteristic trc = frame->color_trc;
  const hdr_color::HdrRgb48PixelPhotometry photo = hdr_color::hdr_rgb48_pixel_photometry(rgb48[0], rgb48[1], rgb48[2], trc, hdr_color::kHlgReferencePeakNits, sdr_white_nits, frame->color_primaries);
  photometry_out = photo;

  const char* transfer = hdr_color::native_hdr_transfer_label(trc);
  if (!photo.valid) {
    return string_sprintf("RGB48(post-conv raw %u,%u,%u) Yvideo=n/a", rgb48[0], rgb48[1], rgb48[2]);
  }

  std::string readout = string_sprintf("RGB48(post-conv %s %u,%u,%u) Yvideo=%.2fnits", transfer, rgb48[0], rgb48[1], rgb48[2], photo.y_bt2020_nits);
  if (hdr_color::is_sdr_comparison_transfer(trc)) {
    readout += string_sprintf(" (SDR white=%.0f nits)", sdr_white_nits);
  }
  return readout;
}

void Display::print_native_hdr_pixel(const AVFrame* left, const AVFrame* right, const int x, const int y, const std::string& left_coord, const std::string& right_coord, const bool left_valid, const bool right_valid) const {
  hdr_color::HdrRgb48PixelPhotometry left_photo{}, right_photo{};
  std::cout << "Left:  " << left_coord;
  if (left_valid) {
    std::cout << ", " << format_native_hdr_pixel(left, x, y, sdr_white_nits_, left_photo);
  }
  std::cout << " - Right: " << right_coord;
  if (right_valid) {
    std::cout << ", " << format_native_hdr_pixel(right, x, y, sdr_white_nits_, right_photo);
  }
  if (left_photo.valid && right_photo.valid) {
    std::cout << string_sprintf("  dY(L-R)=%+.2fnits", left_photo.y_bt2020_nits - right_photo.y_bt2020_nits);
  }
  std::cout << "  [pre-OS linear content; not measured panel output]" << std::endl;
}

void Display::print_native_hdr_metrics(const AVFrame* left_frame, const AVFrame* right_frame) {
  const int left_orig_w = FrameMetadata::get_original_width(left_frame, left_frame->width);
  const int left_orig_h = FrameMetadata::get_original_height(left_frame, left_frame->height);
  const int right_orig_w = FrameMetadata::get_original_width(right_frame, right_frame->width);
  const int right_orig_h = FrameMetadata::get_original_height(right_frame, right_frame->height);

  if (conversion_fit_ == ConversionFit::Native && !metrics_padding_warned_) {
    const bool has_padding = (left_orig_w > 0 && left_orig_h > 0 && (left_orig_w < video_width_ || left_orig_h < video_height_)) ||
                             (right_orig_w > 0 && right_orig_h > 0 && (right_orig_w < video_width_ || right_orig_h < video_height_));
    if (has_padding) {
      std::cerr << "HDR PQ luminance metrics exclude native-fit canvas padding when possible." << std::endl;
      metrics_padding_warned_ = true;
    }
  }

  const SDL_Rect roi = hdr_luminance_metrics::intersect_native_valid_metrics_roi(
      conversion_fit_, video_width_, video_height_, left_orig_w, left_orig_h, right_orig_w, right_orig_h, get_visible_roi_in_single_frame_coordinates());

  if (roi.w <= 0 || roi.h <= 0) {
    std::cerr << "ROI has no overlapping valid picture content, skipping PQ luminance metrics" << std::endl;
  } else {
    SDL_Rect effective_roi_left{};
    SDL_Rect effective_roi_right{};
    const AVFramePtr left_crop(crop_rgb_frame(left_frame, roi, &effective_roi_left), frame_deleter);
    const AVFramePtr right_crop(crop_rgb_frame(right_frame, roi, &effective_roi_right), frame_deleter);

    if (!SDL_RectsEqual(&effective_roi_left, &effective_roi_right)) {
      std::cerr << "Error: Left and right effective ROIs are different for HDR metrics" << std::endl;
    } else {
      const int crop_width = effective_roi_left.w;
      const int crop_height = effective_roi_left.h;
      const hdr_luminance_metrics::PqLuminanceCompareResult metrics = hdr_luminance_metrics::compare_rgb48_crops(*left_crop, *right_crop, crop_width, crop_height, sdr_white_nits_);

      if (!metrics.ok) {
        std::cerr << "PQ luminance metrics: " << metrics.error << std::endl;
      } else {
        const std::string roi_str =
            (crop_width < video_width_ || crop_height < video_height_)
                ? string_sprintf("  (%d,%d)-(%d,%d) @%dx%d", effective_roi_left.x, effective_roi_left.y, effective_roi_left.x + crop_width - 1, effective_roi_left.y + crop_height - 1, metrics.sample_width,
                                 metrics.sample_height)
                : string_sprintf("  @%dx%d", metrics.sample_width, metrics.sample_height);

        std::cout << string_sprintf("PQ luminance metrics: [%s|%s] PSNR(%s), SSIM(%s), VMAF(n/a)%s  [luma-only BT.2020 Y→PQ; peak=1; on-demand subsample; not chroma or perceptual HDR score]",
                                    format_position(ffmpeg::pts_in_secs(left_frame), false).c_str(), format_position(ffmpeg::pts_in_secs(right_frame), false).c_str(), metrics.psnr.c_str(), metrics.ssim.c_str(),
                                    roi_str.c_str())
                  << std::endl;
      }
    }
  }
}
