#include "display.h"
#include <iostream>
extern "C" {
#include <libavutil/intreadwrite.h>
}
#include "ffmpeg.h"
#include "frame_metadata.h"
#include "hdr_difference.h"
#include "hdr_luminance_metrics.h"
#include "hdr_native_fp16_upload.h"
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

void Display::upload_native_hdr_video(const AVFrame& left, const AVFrame& right, const SDL_Rect& left_roi, const SDL_Rect& right_roi, const SDL_Rect& right_destination) {
  const bool tight_roi = hdr_native_upload_staging::roi_tight_staging_enabled();
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.scrgb_content_white_nits = scrgb_content_white_nits_;
  ctx.sdr_white_nits = sdr_white_nits_;
  ctx.diff_mode = diff_mode_;
  ctx.diff_luma_only = diff_luma_only_;
  ctx.sdr_lut = &sdr_hdr_upload_lut_;
  ctx.row_workers = &row_workers_;

  // The pinned Metal and D3D11 backends can expose the upload buffer
  // directly. Keep the staged path for failed locks and the tight ROI option.
  if (!tight_roi && mode_ == Mode::Split && left_roi.w > 0 && right_roi.w > 0 && left_roi.w + right_roi.w == video_width_) {
    const SDL_Rect full{0, 0, video_width_, video_height_};
    const auto write = [&](uint16_t* pixels, int pitch) { hdr_native_fp16_upload::convert_split(left, right, left_roi.w, pixels, pitch, ctx, subtraction_mode_); };
    if (!hdr_output::try_write_fp16_texture(video_texture_, full, write)) {
      const int pitch = hdr_native_upload_staging::fp16_staging_pitch_bytes(video_width_, full, false);
      auto* pixels = hdr_staging_.ensure(hdr_native_upload_staging::fp16_staging_element_count(video_width_, video_height_, full, false));
      write(pixels, pitch);
      update_texture(&full, pixels, pitch, "native HDR split");
    }
    return;
  }

  const auto upload_region = [&](const AVFrame& frame, const SDL_Rect& roi, const SDL_Rect& destination, const AVFrame* subtract_from) {
    const auto write = [&](uint16_t* pixels, int pitch) { hdr_native_fp16_upload::convert_hdr_region(frame, pixels, pitch, roi, true, ctx, subtract_from); };
    if (!tight_roi && hdr_output::try_write_fp16_texture(video_texture_, destination, write)) {
      return;
    }
    const auto prepared = hdr_native_fp16_upload::prepare_texture_upload(hdr_staging_, video_width_, video_height_, frame, roi, destination, tight_roi, ctx, subtract_from);
    update_texture(&prepared.sdl.destination, prepared.sdl.pixels, prepared.sdl.pitch_bytes, subtract_from ? "update (native HDR difference)" : "update (native HDR scRGB)");
  };
  if (left_roi.w > 0) {
    upload_region(left, left_roi, left_roi, nullptr);
  }
  if (right_roi.w > 0) {
    upload_region(right, right_roi, right_destination, subtraction_mode_ ? &left : nullptr);
  }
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
