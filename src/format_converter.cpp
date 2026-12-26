#include "format_converter.h"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include "ffmpeg.h"
#include "frame_metadata.h"
#include "row_workers.h"
extern "C" {
#include "libavutil/imgutils.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
}

static constexpr int FIXED_1_0 = (1 << 16);

inline int get_sws_colorspace(const AVColorSpace color_space) {
  switch (color_space) {
    case AVCOL_SPC_BT709:
      return SWS_CS_ITU709;
    case AVCOL_SPC_FCC:
      return SWS_CS_FCC;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      return SWS_CS_SMPTE170M;
    case AVCOL_SPC_SMPTE240M:
      return SWS_CS_SMPTE240M;
    case AVCOL_SPC_BT2020_CL:
    case AVCOL_SPC_BT2020_NCL:
      return SWS_CS_BT2020;
    default:
      break;
  }

  return SWS_CS_ITU601;
}

inline int get_sws_range(const AVColorRange color_range) {
  return color_range == AVCOL_RANGE_JPEG ? 1 : 0;
}

// sws_scale can copy limited RGB codes unchanged even when asked for full
// range. Expand the nominal 16..235 interval in the RGB48 output domain,
// before any transfer function is applied. Use unsigned math for the product.
static void expand_limited_rgb48(AVFrame& frame, const ContentRect& content) {
  constexpr int black = 16 << 8;
  constexpr int white = 235 << 8;
  constexpr unsigned span = white - black;
  for (int y = 0; y < content.height; ++y) {
    auto* sample = frame.data[0] + static_cast<ptrdiff_t>(content.y + y) * frame.linesize[0] + content.x * 6;
    for (int i = 0; i < content.width * 3; ++i, sample += 2) {
      const int code = AV_RL16(sample);
      const unsigned offset = std::min(white, std::max(black, code)) - black;
      AV_WL16(sample, (offset * 65535U + span / 2) / span);
    }
  }
}

FormatConverter::FormatConverter(const size_t src_width,
                                 const size_t src_height,
                                 const size_t dest_width,
                                 const size_t dest_height,
                                 const AVPixelFormat src_pixel_format,
                                 const AVPixelFormat dest_pixel_format,
                                 const AVColorSpace src_color_space,
                                 const AVColorRange src_color_range,
                                 const ConversionFit conversion_fit,
                                 const Side& side,
                                 const int flags,
                                 const bool hdr_force_full_range_rgb_output,
                                 const float hdr_gain,
                                 const hdr_color::HlgReference hlg)
    : SideAware(side),
      src_width_{src_width},
      src_height_{src_height},
      src_pixel_format_{src_pixel_format},
      dest_width_{dest_width},
      dest_height_{dest_height},
      dest_pixel_format_{dest_pixel_format},
      conversion_fit_{conversion_fit},
      hdr_force_full_range_rgb_output_{hdr_force_full_range_rgb_output},
      hdr_gain_{hdr_gain},
      hlg_{hlg},
      src_color_space_{src_color_space},
      src_color_range_{src_color_range},
      active_flags_(flags),
      pending_flags_(flags) {
  ScopedLogSide scoped_log_side(side);
  if (hdr_gain_ != 1.0F && (!hdr_force_full_range_rgb_output_ || dest_pixel_format_ != AV_PIX_FMT_RGB48LE)) {
    throw std::invalid_argument("HDR input gain requires full-range RGB48 output");
  }

  ensure_source_fits_canvas();
  init();
}

FormatConverter::~FormatConverter() {
  free();
  av_freep(&native_scratch_);

  native_scratch_linesize_ = 0;
  native_scratch_bytes_ = 0;
}

void FormatConverter::ensure_source_fits_canvas() const {
  if (conversion_fit_ != ConversionFit::Native) {
    return;
  }
  if (src_width_ > dest_width_ || src_height_ > dest_height_) {
    throw std::runtime_error("Filtered frame " + std::to_string(src_width_) + "x" + std::to_string(src_height_) + " does not fit conversion canvas " + std::to_string(dest_width_) + "x" + std::to_string(dest_height_));
  }
}

void FormatConverter::ensure_native_scratch(const int width, const int height) {
  int linesize[4] = {0, 0, 0, 0};

  if (av_image_fill_linesizes(linesize, dest_pixel_format_, width) < 0) {
    throw ffmpeg::Error{"Could not compute native conversion scratch linesize"};
  }

  const int aligned_linesize = (linesize[0] + 63) & ~63;
  const size_t bytes = static_cast<size_t>(aligned_linesize) * static_cast<size_t>(height);

  if (bytes > native_scratch_bytes_) {
    uint8_t* scratch = static_cast<uint8_t*>(av_malloc(bytes));

    if (scratch == nullptr) {
      throw ffmpeg::Error{"Could not allocate native conversion scratch"};
    }

    av_freep(&native_scratch_);

    native_scratch_ = scratch;
    native_scratch_bytes_ = bytes;
  }

  native_scratch_linesize_ = aligned_linesize;
}

int FormatConverter::packed_dest_bytes_per_pixel() const {
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(dest_pixel_format_);
  if (desc == nullptr) {
    throw ffmpeg::Error{"Unknown destination pixel format"};
  }

  const bool packed_rgb = ((desc->flags & AV_PIX_FMT_FLAG_RGB) != 0) && ((desc->flags & AV_PIX_FMT_FLAG_PLANAR) == 0) && ((desc->flags & AV_PIX_FMT_FLAG_BITSTREAM) == 0);
  if (!packed_rgb || av_pix_fmt_count_planes(dest_pixel_format_) != 1) {
    throw ffmpeg::Error{"Destination pixel format is not packed byte RGB"};
  }

  const int bits = av_get_padded_bits_per_pixel(desc);
  if (bits <= 0 || (bits % 8) != 0) {
    throw ffmpeg::Error{"Destination pixel format is not packed byte RGB"};
  }

  return bits / 8;
}

void FormatConverter::init() {
  const int sws_dest_w = (conversion_fit_ == ConversionFit::Native) ? static_cast<int>(src_width_) : static_cast<int>(dest_width_);
  const int sws_dest_h = (conversion_fit_ == ConversionFit::Native) ? static_cast<int>(src_height_) : static_cast<int>(dest_height_);

  conversion_context_ = sws_getContext(
      // Source
      static_cast<int>(src_width()), static_cast<int>(src_height()), src_pixel_format(),
      // Destination
      sws_dest_w, sws_dest_h, dest_pixel_format(),
      // Filters
      active_flags_, nullptr, nullptr, nullptr);

  if (conversion_context_ == nullptr) {
    throw ffmpeg::Error{"Could not initialize format conversion context"};
  }

  const int sws_color_space = get_sws_colorspace(src_color_space_);
  // For limited RGB ask swscale to preserve the codes, so the explicit
  // expansion below is applied exactly once even across FFmpeg versions.
  const auto* desc = av_pix_fmt_desc_get(src_pixel_format_);
  expand_limited_rgb_ = hdr_force_full_range_rgb_output_ && dest_pixel_format_ == AV_PIX_FMT_RGB48LE && src_color_range_ == AVCOL_RANGE_MPEG && desc && (desc->flags & AV_PIX_FMT_FLAG_RGB);
  const int sws_src_range = expand_limited_rgb_ ? 1 : get_sws_range(src_color_range_);
  const int sws_dst_range = hdr_force_full_range_rgb_output_ ? 1 : sws_src_range;
  const int* yuv2rgb_coeffs = sws_getCoefficients(sws_color_space);

  sws_setColorspaceDetails(conversion_context_, yuv2rgb_coeffs, sws_src_range, yuv2rgb_coeffs, sws_dst_range, 0, FIXED_1_0, FIXED_1_0);
}

void FormatConverter::free() {
  sws_freeContext(conversion_context_);
  conversion_context_ = nullptr;
}

void FormatConverter::reinit() {
  free();
  init();
}

size_t FormatConverter::src_width() const {
  return src_width_;
}

size_t FormatConverter::src_height() const {
  return src_height_;
}

AVPixelFormat FormatConverter::src_pixel_format() const {
  return src_pixel_format_;
}

size_t FormatConverter::dest_width() const {
  return dest_width_;
}

size_t FormatConverter::dest_height() const {
  return dest_height_;
}

AVPixelFormat FormatConverter::dest_pixel_format() const {
  return dest_pixel_format_;
}

void FormatConverter::set_pending_flags(const int flags) {
  pending_flags_.store(flags, std::memory_order_relaxed);
}

void FormatConverter::apply_hdr_gain(AVFrame& frame, const ContentRect& content) {
  if (!gain_lut_ || gain_transfer_ != frame.color_trc) {
    gain_lut_ = hdr_color::make_rgb48_gain_lut(frame.color_trc, hdr_gain_, hlg_);
    gain_transfer_ = frame.color_trc;
  }
  const auto apply_rows = [&](const int begin, const int end) {
    const auto* lut = gain_lut_->data();
    const int samples_per_row = content.width * 3;
    for (int y = begin; y < end; ++y) {
      auto* sample = frame.data[0] + static_cast<ptrdiff_t>(content.y + y) * frame.linesize[0] + content.x * 6;
      for (int i = 0; i < samples_per_row; ++i, sample += 2) {
        AV_WL16(sample, lut[AV_RL16(sample)]);
      }
    }
  };

  // Each input has its own converter. Reserve a small pool only for large frames.
  const bool large = static_cast<int64_t>(content.width) * content.height >= 1024 * 1024;
  if (large && !gain_workers_) {
    const auto count = std::min(4U, std::thread::hardware_concurrency() / 2);
    if (count > 1) {
      gain_workers_ = std::make_unique<RowWorkers>(count);
    }
  }
  if (large && gain_workers_) {
    gain_workers_->run_dynamic(content.height, apply_rows, 64);
  } else {
    apply_rows(0, content.height);
  }
}

void FormatConverter::operator()(AVFrame* src, AVFrame* dst) {
  bool must_reinit = false;

  if (src_width_ != static_cast<size_t>(src->width)) {
    src_width_ = src->width;
    must_reinit = true;
  }
  if (src_height_ != static_cast<size_t>(src->height)) {
    src_height_ = src->height;
    must_reinit = true;
  }
  if (src_pixel_format_ != src->format) {
    if (src->format == AV_PIX_FMT_NONE) {
      throw ffmpeg::Error{"Format converter got a source frame with invalid pixel format"};
    }

    src_pixel_format_ = static_cast<AVPixelFormat>(src->format);
    must_reinit = true;
  }
  if (src_color_space_ != src->colorspace) {
    src_color_space_ = src->colorspace;
    must_reinit = true;
  }
  if (src_color_range_ != src->color_range) {
    src_color_range_ = src->color_range;
    must_reinit = true;
  }
  const int pending_flags = pending_flags_.load(std::memory_order_relaxed);
  if (pending_flags != active_flags_) {
    active_flags_ = pending_flags;
    must_reinit = true;
  }

  if (must_reinit) {
    ensure_source_fits_canvas();
    reinit();
  }

  FrameMetadata::set_original_dimensions(dst, src->width, src->height);
  FrameMetadata::set_key(dst, FrameMetadata::make_frame_key(src));

  uint8_t* dst_planes[4] = {dst->data[0], dst->data[1], dst->data[2], dst->data[3]};
  int dst_linesizes[4] = {dst->linesize[0], dst->linesize[1], dst->linesize[2], dst->linesize[3]};

  bool canvas_filled = false;

  const ContentRect content = content_rect_in_canvas(conversion_fit_, static_cast<int>(dest_width_), static_cast<int>(dest_height_), static_cast<int>(src_width_), static_cast<int>(src_height_));
  const auto scale_into = [&](uint8_t** planes, const int* strides) {
    const int rows = ffmpeg::check(sws_scale(conversion_context_, src->data, src->linesize, 0, static_cast<int>(src_height_), planes, strides));
    if (hdr_force_full_range_rgb_output_ && rows != content.height) {
      throw ffmpeg::Error{"Incomplete native HDR RGB conversion"};
    }
  };
  if (conversion_fit_ == ConversionFit::Native) {
    const bool has_padding = (content.x != 0) || (content.y != 0) || (content.width != static_cast<int>(dest_width_)) || (content.height != static_cast<int>(dest_height_));

    if (has_padding) {
      const int bpp = packed_dest_bytes_per_pixel();
      if (dst->data[0] == nullptr || dst->linesize[0] < static_cast<int>(dest_width_) * bpp) {
        throw ffmpeg::Error{"Invalid native conversion canvas"};
      }
      const size_t pitch = dst->linesize[0];
      const size_t bottom = content.y + content.height;
      // Only clear the bars. All content pixels are overwritten below.
      std::memset(dst->data[0], 0, pitch * content.y);
      std::memset(dst->data[0] + pitch * bottom, 0, pitch * (dest_height_ - bottom));

      if (content.width != static_cast<int>(dest_width_)) {
        // A matching packed RGB source already has the rows we need.
        // Otherwise convert into aligned scratch first. An interior canvas
        // pointer may be unaligned, and a scaler can overwrite a narrow bar.
        const uint8_t* pixels = src->data[0];
        int stride = src->linesize[0];
        if (src_pixel_format_ != dest_pixel_format_) {
          ensure_native_scratch(content.width, content.height);
          uint8_t* scratch_planes[4] = {native_scratch_, nullptr, nullptr, nullptr};
          int scratch_linesizes[4] = {native_scratch_linesize_, 0, 0, 0};
          scale_into(scratch_planes, scratch_linesizes);
          pixels = native_scratch_;
          stride = native_scratch_linesize_;
        }

        const size_t left_bytes = content.x * bpp;
        const size_t row_bytes = content.width * bpp;
        const size_t right_bytes = pitch - left_bytes - row_bytes;
        for (int y = 0; y < content.height; ++y) {
          uint8_t* row = dst->data[0] + pitch * (content.y + y);
          std::memset(row, 0, left_bytes);
          std::memcpy(row + left_bytes, pixels + static_cast<ptrdiff_t>(y) * stride, row_bytes);
          std::memset(row + left_bytes + row_bytes, 0, right_bytes);
        }

        canvas_filled = true;
      } else if (content.y != 0) {
        dst_planes[0] = dst->data[0] + static_cast<ptrdiff_t>(content.y) * dst->linesize[0];
        dst_planes[1] = nullptr;
        dst_planes[2] = nullptr;
        dst_planes[3] = nullptr;
      }
    }
  }

  if (!canvas_filled) {
    scale_into(dst_planes, dst_linesizes);
  }

  dst->format = dest_pixel_format();
  dst->width = static_cast<int>(dest_width());
  dst->height = static_cast<int>(dest_height());
  if (hdr_force_full_range_rgb_output_) {
    dst->color_range = AVCOL_RANGE_JPEG;
    dst->colorspace = src->colorspace;
    dst->color_primaries = src->color_primaries;
    dst->color_trc = src->color_trc;
    if (expand_limited_rgb_) {
      expand_limited_rgb48(*dst, content);
    }
    // Adjust the shared input once, before playback, analysis and PNG export.
    if (hdr_gain_ != 1.0F) {
      apply_hdr_gain(*dst, content);
    }
  }
}
