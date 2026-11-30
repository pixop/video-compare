#include "hdr_metadata.h"
#include "hdr_color.h"
#include <stdexcept>
#include <string>
#include "string_utils.h"
extern "C" {
#include <libavutil/pixdesc.h>
}

namespace hdr_metadata {
namespace {

AVColorPrimaries parse_primaries_name(const std::string& name) {
  if (name.empty()) {
    return AVCOL_PRI_UNSPECIFIED;
  }
  const int value = av_color_primaries_from_name(name.c_str());
  if (value == -1) {
    throw std::runtime_error{"Unknown color primaries '" + name + "'"};
  }
  return static_cast<AVColorPrimaries>(value);
}

AVColorTransferCharacteristic parse_trc_name(const std::string& name) {
  if (name.empty()) {
    return AVCOL_TRC_UNSPECIFIED;
  }
  if (name == "bt2020-10" || name == "bt2020-12") {
    throw std::runtime_error{"Transfer '" + name + "' is not PQ; use smpte2084 for HDR10"};
  }
  const int value = av_color_transfer_from_name(name.c_str());
  if (value == -1) {
    throw std::runtime_error{"Unknown transfer characteristics '" + name + "'"};
  }
  return static_cast<AVColorTransferCharacteristic>(value);
}

AVColorSpace parse_matrix_name(const std::string& name) {
  if (name.empty()) {
    return AVCOL_SPC_UNSPECIFIED;
  }
  if (name == "bt2020c" || name == "bt2020-cl" || name == "bt2020_cl") {
    throw std::runtime_error{"Color matrix '" + name + "' is BT.2020 CL, not supported for --hdr (use bt2020nc)"};
  }
  const int value = av_color_space_from_name(name.c_str());
  if (value == -1) {
    throw std::runtime_error{"Unknown color space '" + name + "'"};
  }
  return static_cast<AVColorSpace>(value);
}

AVColorRange parse_range_name(const std::string& name) {
  if (name.empty()) {
    return AVCOL_RANGE_UNSPECIFIED;
  }
  if (name == "tv" || name == "mpeg" || name == "limited") {
    return AVCOL_RANGE_MPEG;
  }
  if (name == "pc" || name == "jpeg" || name == "full") {
    return AVCOL_RANGE_JPEG;
  }
  throw std::runtime_error{"Unknown color range '" + name + "'"};
}

}  // namespace

NativeColorTags apply_native_color_overrides(NativeColorTags tags, const InputVideo& input) {
  if (!input.color_primaries.empty()) {
    tags.primaries = parse_primaries_name(input.color_primaries);
  }
  if (!input.color_trc.empty()) {
    tags.trc = parse_trc_name(input.color_trc);
  }
  if (!input.color_space.empty()) {
    tags.matrix = parse_matrix_name(input.color_space);
  }
  if (!input.color_range.empty()) {
    tags.range = parse_range_name(input.color_range);
  }
  return tags;
}

void validate_native_cli_color_overrides(const InputVideo& input) {
  apply_native_color_overrides({}, input);
}

bool is_native_hdr_transfer(const AVColorTransferCharacteristic trc) {
  return trc == AVCOL_TRC_SMPTE2084 || trc == AVCOL_TRC_ARIB_STD_B67;
}

bool is_native_comparison_transfer(const AVColorTransferCharacteristic trc) {
  return is_native_hdr_transfer(trc) || hdr_color::is_sdr_comparison_transfer(trc);
}

bool is_still_jpeg_input(const AVCodecID codec, const std::string& demuxer_name) {
  return codec == AV_CODEC_ID_MJPEG && (demuxer_name == "image2" || demuxer_name == "image2pipe" || demuxer_name == "jpeg_pipe");
}

void fill_native_comparison_color_defaults(NativeColorTags& tags, const bool jpeg_still) {
  const auto* desc = av_pix_fmt_desc_get(tags.pixel_format);
  const bool rgb = desc && (desc->flags & AV_PIX_FMT_FLAG_RGB) != 0;
  if (tags.trc == AVCOL_TRC_UNSPECIFIED && tags.primaries != AVCOL_PRI_BT2020) {
    tags.trc = jpeg_still ? AVCOL_TRC_IEC61966_2_1 : AVCOL_TRC_BT709;
  }
  const bool sd_matrix = tags.matrix == AVCOL_SPC_SMPTE170M || tags.matrix == AVCOL_SPC_BT470BG;
  if (tags.primaries == AVCOL_PRI_UNSPECIFIED && is_native_comparison_transfer(tags.trc) &&
      (!sd_matrix || jpeg_still || is_native_hdr_transfer(tags.trc))) {
    tags.primaries = is_native_hdr_transfer(tags.trc) ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
  }
  if (tags.matrix == AVCOL_SPC_UNSPECIFIED) {
    tags.matrix = rgb ? AVCOL_SPC_RGB : (is_native_hdr_transfer(tags.trc) ? AVCOL_SPC_BT2020_NCL :
                                        (jpeg_still || hdr_color::is_bt601_primaries(tags.primaries)) ? AVCOL_SPC_SMPTE170M : AVCOL_SPC_BT709);
  }
  if (tags.range == AVCOL_RANGE_UNSPECIFIED) {
    tags.range = rgb || jpeg_still ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  }
}

void validate_effective_native_hdr_tags(const std::string& side, const NativeColorTags& tags) {
  if (!is_native_comparison_transfer(tags.trc)) {
    throw std::runtime_error{side + ": --hdr supports BT.601/BT.709 SDR, sRGB, PQ, or HLG"};
  }
  const bool srgb = tags.trc == AVCOL_TRC_IEC61966_2_1;
  const bool sdr = hdr_color::is_sdr_comparison_transfer(tags.trc);
  const bool sd = hdr_color::is_bt601_primaries(tags.primaries);
  const bool primaries_ok = sdr ? (tags.primaries == AVCOL_PRI_BT709 || (!srgb && sd)) : tags.primaries == AVCOL_PRI_BT2020;
  const auto matrix = sdr ? AVCOL_SPC_BT709 : AVCOL_SPC_BT2020_NCL;
  if (!primaries_ok) {
    throw std::runtime_error{side + (sdr ? ": SDR comparison requires BT.709 or explicitly tagged BT.601 primaries (BT.470BG or SMPTE 170M)" :
                                          ": --hdr requires BT.2020 primaries for PQ or HLG")};
  }
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(tags.pixel_format);
  if (!desc) {
    throw std::runtime_error{side + ": unknown decoder pixel format"};
  }
  const bool rgb = (desc->flags & AV_PIX_FMT_FLAG_RGB) != 0;
  const bool sd_ycbcr = (srgb || sd) && (tags.matrix == AVCOL_SPC_SMPTE170M || tags.matrix == AVCOL_SPC_BT470BG);
  if (tags.matrix != matrix && tags.matrix != AVCOL_SPC_UNSPECIFIED && !(rgb && tags.matrix == AVCOL_SPC_RGB) && !sd_ycbcr) {
    throw std::runtime_error{side + (sdr ? ": unsupported YCbCr matrix for SDR comparison" : ": --hdr requires the bt2020nc matrix for PQ or HLG")};
  }
}

void validate_hdr_filtered_frame(const std::string& side, const AVFrame& frame) {
  // Filters can leave the decoded YUV layout intact; the converter produces RGB48LE.
  NativeColorTags tags;
  tags.primaries = frame.color_primaries;
  tags.trc = frame.color_trc;
  tags.matrix = frame.colorspace;
  tags.range = frame.color_range;
  tags.pixel_format = static_cast<AVPixelFormat>(frame.format);
  validate_effective_native_hdr_tags(side, tags);
}

void validate_hdr_converted_frame(const std::string& side, const AVFrame& frame) {
  if (frame.format != AV_PIX_FMT_RGB48LE) {
    throw std::runtime_error{side + ": native HDR conversion must output RGB48LE"};
  }
  if (frame.color_range != AVCOL_RANGE_JPEG) {
    throw std::runtime_error{side + ": native HDR conversion must output full-range (pc) RGB48"};
  }
  if (frame.colorspace == AVCOL_SPC_BT2020_CL) {
    throw std::runtime_error{side + ": native HDR conversion produced BT.2020 CL"};
  }
}

}  // namespace hdr_metadata