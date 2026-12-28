#include "display.h"
#include <iostream>
extern "C" {
#include <libavutil/intreadwrite.h>
}
#include "conversion_geometry.h"
#include "display_readout.h"
#include "frame_metadata.h"
#include "hdr_luminance_metrics.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_native_upload_staging.h"
#include "hdr_preview.h"

namespace {
const auto frame_deleter = [](AVFrame* frame) { av_frame_free(&frame); };
using AVFramePtr = std::unique_ptr<AVFrame, decltype(frame_deleter)>;
}  // namespace

AVFrame* Display::capture_native_hdr_screenshot() {
  const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(SDL_RenderReadPixels(renderer_, nullptr), SDL_DestroySurface);
  if (!surface) {
    throw std::runtime_error(std::string("SDL framebuffer readback failed: ") + SDL_GetError());
  }
  if (native_output() && surface->format != SDL_PIXELFORMAT_RGBA64_FLOAT) {
    throw std::runtime_error(std::string("Expected an RGBA16F framebuffer, got ") + SDL_GetPixelFormatName(surface->format));
  }

  AVFramePtr frame(av_frame_alloc(), frame_deleter);
  if (!frame) {
    throw std::runtime_error("Could not allocate the HDR screenshot frame");
  }
  frame->format = AV_PIX_FMT_RGB48LE;
  frame->width = surface->w;
  frame->height = surface->h;
  frame->color_primaries = native_output() ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
  frame->color_trc = native_output() ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_IEC61966_2_1;
  frame->colorspace = AVCOL_SPC_RGB;
  frame->color_range = AVCOL_RANGE_JPEG;
  if (av_frame_get_buffer(frame.get(), 0) < 0) {
    throw std::runtime_error("Could not allocate HDR screenshot pixels");
  }

  if (hdr_preview_active()) {
    if (!SDL_ConvertPixelsAndColorspace(surface->w, surface->h, surface->format, SDL_GetSurfaceColorspace(surface.get()), 0, surface->pixels, surface->pitch,
                                       SDL_PIXELFORMAT_RGB48, SDL_COLORSPACE_SRGB, 0, frame->data[0], frame->linesize[0])) {
      throw std::runtime_error(std::string("SDR preview readback failed: ") + SDL_GetError());
    }
    return frame.release();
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

void Display::upload_hdr_preview(const AVFrame& left, const AVFrame& right, const SDL_Rect& left_roi, const SDL_Rect& right_roi, const SDL_Rect& right_destination) {
  const hdr_preview::Settings settings{video_texture_->format, hdr_options_.exposure_ev, displayed_hdr_levels(), subtraction_mode_, diff_mode_, diff_luma_only_};
  const bool staged = hdr_native_upload_staging::roi_tight_staging_enabled();
  const auto upload = [&](const SDL_Rect& roi, const SDL_Rect& destination, int left_width) {
    const auto write = [&](uint32_t* pixels, int pitch) { hdr_preview::convert(left, right, roi, left_width, pixels, pitch, settings, row_workers_); };
    if (!staged && hdr_output::try_write_texture<uint32_t>(video_texture_, destination, write)) {
      return;
    }
    const int pitch = roi.w * sizeof(uint32_t);
    const size_t count = static_cast<size_t>(roi.w) * roi.h;
    if (preview_staging_.size() < count) {
      preview_staging_.resize(count);
    }
    write(preview_staging_.data(), pitch);
    update_texture(&destination, preview_staging_.data(), pitch, "HDR preview");
  };
  if (!staged && mode_ == Mode::Split && left_roi.w > 0 && right_roi.w > 0) {
    const SDL_Rect both{left_roi.x, 0, left_roi.w + right_roi.w, video_height_};
    upload(both, both, left_roi.w);
    return;
  }
  if (left_roi.w > 0) {
    upload(left_roi, left_roi, left_roi.w);
  }
  if (right_roi.w > 0) {
    upload(right_roi, right_destination, 0);
  }
}

void Display::upload_native_hdr_video(const AVFrame& left, const AVFrame& right, const SDL_Rect& left_roi, const SDL_Rect& right_roi, const SDL_Rect& right_destination) {
  const bool tight_roi = hdr_native_upload_staging::roi_tight_staging_enabled();
  hdr_native_fp16_upload::UploadContext ctx;
  ctx.scrgb_content_white_nits = scrgb_content_white_nits_;
  ctx.levels = displayed_hdr_levels();
  ctx.diff_mode = diff_mode_;
  ctx.diff_luma_only = diff_luma_only_;
  ctx.sdr_lut = &sdr_hdr_upload_lut_;
  ctx.row_workers = &row_workers_;

  // The pinned Metal and D3D11 backends can expose the upload buffer
  // directly. Keep the staged path for failed locks and the tight ROI option.
  if (!tight_roi && mode_ == Mode::Split && left_roi.w > 0 && right_roi.w > 0 && left_roi.w + right_roi.w == video_width_) {
    const SDL_Rect full{0, 0, video_width_, video_height_};
    const auto write = [&](uint16_t* pixels, int pitch) { hdr_native_fp16_upload::convert_split(left, right, left_roi.w, pixels, pitch, ctx, subtraction_mode_); };
    if (!hdr_output::try_write_texture<uint16_t>(video_texture_, full, write)) {
      const int pitch = hdr_native_upload_staging::fp16_staging_pitch_bytes(video_width_, full, false);
      auto* pixels = hdr_staging_.ensure(hdr_native_upload_staging::fp16_staging_element_count(video_width_, video_height_, full, false));
      write(pixels, pitch);
      update_texture(&full, pixels, pitch, "native HDR split");
    }
    return;
  }

  const auto upload_region = [&](const AVFrame& frame, const SDL_Rect& roi, const SDL_Rect& destination, const AVFrame* subtract_from, hdr_native_fp16_upload::Pane pane) {
    const auto write = [&](uint16_t* pixels, int pitch) { hdr_native_fp16_upload::convert_hdr_region(frame, pixels, pitch, roi, true, ctx, subtract_from, pane); };
    if (!tight_roi && hdr_output::try_write_texture<uint16_t>(video_texture_, destination, write)) {
      return;
    }
    const auto prepared = hdr_native_fp16_upload::prepare_texture_upload(hdr_staging_, video_width_, video_height_, frame, roi, destination, tight_roi, ctx, subtract_from, pane);
    update_texture(&prepared.sdl.destination, prepared.sdl.pixels, prepared.sdl.pitch_bytes, subtract_from ? "update (native HDR difference)" : "update (native HDR scRGB)");
  };
  if (left_roi.w > 0) {
    upload_region(left, left_roi, left_roi, nullptr, hdr_native_fp16_upload::Pane::Left);
  }
  if (right_roi.w > 0) {
    upload_region(right, right_roi, right_destination, subtraction_mode_ ? &left : nullptr, hdr_native_fp16_upload::Pane::Right);
  }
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

  const auto visible = get_visible_roi_in_single_frame_coordinates();
  const auto overlap = common_content_in_canvas(conversion_fit_, video_width_, video_height_, left_orig_w, left_orig_h, right_orig_w, right_orig_h,
                                                {visible.x, visible.y, visible.w, visible.h});
  const SDL_Rect roi{overlap.x, overlap.y, overlap.width, overlap.height};

  if (roi.w <= 0 || roi.h <= 0) {
    std::cerr << "ROI has no overlapping valid picture content, skipping PQ luminance metrics" << std::endl;
  } else {
    SDL_Rect effective_roi_left{};
    SDL_Rect effective_roi_right{};
    const auto left_crop = display_readout::crop_rgb_frame(left_frame, roi, effective_roi_left);
    const auto right_crop = display_readout::crop_rgb_frame(right_frame, roi, effective_roi_right);

    if (!SDL_RectsEqual(&effective_roi_left, &effective_roi_right)) {
      std::cerr << "Error: Left and right effective ROIs are different for HDR metrics" << std::endl;
    } else {
      const int crop_width = effective_roi_left.w;
      const int crop_height = effective_roi_left.h;
      const hdr_luminance_metrics::PqLuminanceCompareResult metrics = hdr_luminance_metrics::compare_rgb48_crops(*left_crop, *right_crop, crop_width, crop_height, displayed_hdr_levels());

      if (!metrics.ok) {
        std::cerr << "PQ luminance metrics: " << metrics.error << std::endl;
      } else {
        std::cout << display_readout::metrics(left_frame, right_frame, effective_roi_left, video_width_, video_height_, metrics) << std::endl;
      }
    }
  }
}
