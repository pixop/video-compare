#include "hdr_metadata.h"
#include <stdexcept>
#include <string>
#include "hdr_color.h"
extern "C" {
#include <libavutil/pixdesc.h>
}

namespace hdr_metadata {
namespace {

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

template <typename Tag>
bool apply_color_override(const std::string& name, Tag& tag, int (*parse)(const char*), const char* (*label)(Tag)) {
  if (name.empty()) {
    return true;
  }

  const int value = parse(name.c_str());
  if (value < 0) {
    return false;
  }

  // Older libavutil accepts a valid prefix, e.g. "bt2020-100" for "bt2020-10".
  const auto parsed = static_cast<Tag>(value);
  const char* canonical = label(parsed);

  if (!canonical || name != canonical) {
    return false;
  }

  tag = parsed;
  return true;
}

NativeColorTags frame_tags(const AVFrame& frame) {
  return {frame.color_primaries, frame.color_trc, frame.colorspace, frame.color_range, static_cast<AVPixelFormat>(frame.format)};
}

std::string describe_color_tags(const std::string& transfer, const std::string& primaries, const std::string& matrix) {
  return " (transfer=" + transfer + ", primaries=" + primaries + ", matrix=" + matrix + ")";
}

std::string describe_color_tags(const NativeColorTags& tags) {
  const auto name = [](const char* label, int value) { return label ? std::string(label) : std::to_string(value); };

  const auto transfer = name(av_color_transfer_name(tags.trc), tags.trc);
  const auto primaries = name(av_color_primaries_name(tags.primaries), tags.primaries);
  const auto matrix = name(av_color_space_name(tags.matrix), tags.matrix);

  return describe_color_tags(transfer, primaries, matrix);
}

}  // namespace

std::string describe_color_tags(const AVFrame& frame) {
  return describe_color_tags(frame_tags(frame));
}

NativeColorTags apply_native_color_overrides(NativeColorTags tags, const InputVideo& input) {
  const auto reject = [&](const char* reason) {
    const auto value = [](const std::string& tag) { return tag.empty() ? "auto" : tag; };

    throw std::runtime_error{input.side_description + ": --hdr " + reason + describe_color_tags(value(input.color_trc), value(input.color_primaries), value(input.color_space))};
  };

  if (!apply_color_override(input.color_primaries, tags.primaries, av_color_primaries_from_name, av_color_primaries_name)) {
    reject("unknown primaries");
  }

  // FFmpeg's encoder also names the two BT.470 curves by their exponent.
  if (input.color_trc == "gamma22") {
    tags.trc = AVCOL_TRC_GAMMA22;
  } else if (input.color_trc == "gamma28") {
    tags.trc = AVCOL_TRC_GAMMA28;
  } else if (!apply_color_override(input.color_trc, tags.trc, av_color_transfer_from_name, av_color_transfer_name)) {
    reject("unknown transfer");
  }

  if (input.color_space == "bt2020c" || input.color_space == "bt2020-cl" || input.color_space == "bt2020_cl") {
    reject("unsupported BT.2020 constant-luminance matrix");
  }

  if (!apply_color_override(input.color_space, tags.matrix, av_color_space_from_name, av_color_space_name)) {
    reject("unknown matrix");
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

  // Wide-gamut video may be SDR, PQ or HLG. Never infer a transfer from its gamut.
  const bool bt2020 = tags.primaries == AVCOL_PRI_BT2020 || tags.matrix == AVCOL_SPC_BT2020_NCL;
  const bool p3_video = tags.primaries == AVCOL_PRI_SMPTE432 && !jpeg_still;

  if (tags.trc == AVCOL_TRC_UNSPECIFIED && !bt2020 && !p3_video) {
    tags.trc = jpeg_still ? AVCOL_TRC_IEC61966_2_1 : AVCOL_TRC_BT709;
  }

  const bool sd_matrix = tags.matrix == AVCOL_SPC_SMPTE170M || tags.matrix == AVCOL_SPC_BT470BG;
  const bool bt2020_transfer = is_native_hdr_transfer(tags.trc) || tags.trc == AVCOL_TRC_BT2020_10 || tags.trc == AVCOL_TRC_BT2020_12;

  if (tags.primaries == AVCOL_PRI_UNSPECIFIED && is_native_comparison_transfer(tags.trc) && (!sd_matrix || jpeg_still || bt2020_transfer)) {
    tags.primaries = bt2020_transfer || tags.matrix == AVCOL_SPC_BT2020_NCL ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
  }

  if (tags.matrix == AVCOL_SPC_UNSPECIFIED) {
    if (rgb) {
      tags.matrix = AVCOL_SPC_RGB;
    } else if (tags.primaries == AVCOL_PRI_BT2020) {
      tags.matrix = AVCOL_SPC_BT2020_NCL;
    } else {
      tags.matrix = jpeg_still || hdr_color::is_bt601_primaries(tags.primaries) ? AVCOL_SPC_SMPTE170M : AVCOL_SPC_BT709;
    }
  }

  if (tags.range == AVCOL_RANGE_UNSPECIFIED) {
    tags.range = rgb || jpeg_still ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  }
}

void validate_effective_native_hdr_tags(const std::string& side, const NativeColorTags& tags) {
  const auto reject = [&](const char* message) { throw std::runtime_error{side + ": --hdr " + message + describe_color_tags(tags)}; };

  if (tags.trc == AVCOL_TRC_UNSPECIFIED) {
    reject("requires a transfer. Set --color-trc for this input");
  }

  if (!is_native_comparison_transfer(tags.trc)) {
    reject("unsupported transfer");
  }

  const bool bt2020 = tags.primaries == AVCOL_PRI_BT2020;

  if (is_native_hdr_transfer(tags.trc)) {
    if (!bt2020) {
      reject("requires BT.2020 primaries for PQ or HLG");
    }
  } else if (!hdr_color::is_supported_sdr_color(tags.trc, tags.primaries)) {
    reject("unsupported SDR primaries for this transfer");
  }

  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(tags.pixel_format);
  if (!desc) {
    reject("unknown decoder pixel format");
  }

  const bool rgb = (desc->flags & AV_PIX_FMT_FLAG_RGB) != 0;
  if (tags.matrix == AVCOL_SPC_UNSPECIFIED || (rgb && tags.matrix == AVCOL_SPC_RGB)) {
    return;
  }

  if (bt2020) {
    if (tags.matrix != AVCOL_SPC_BT2020_NCL) {
      reject("requires the bt2020nc matrix for BT.2020 YCbCr");
    }

    return;
  }

  // JPEG can carry a BT.601 matrix with sRGB transfer and BT.709 or P3 primaries.
  const bool sd_matrix = tags.matrix == AVCOL_SPC_SMPTE170M || tags.matrix == AVCOL_SPC_BT470BG;
  const bool allow_sd_matrix = tags.trc == AVCOL_TRC_IEC61966_2_1 || hdr_color::is_bt601_primaries(tags.primaries);

  if (tags.matrix != AVCOL_SPC_BT709 && !(sd_matrix && allow_sd_matrix)) {
    reject("unsupported YCbCr matrix for SDR comparison");
  }
}

void validate_hdr_filtered_frame(const std::string& side, const AVFrame& frame) {
  // Filters can leave the decoded YUV layout intact; the converter produces RGB48LE.
  validate_effective_native_hdr_tags(side, frame_tags(frame));
}

void validate_hdr_converted_frame(const std::string& side, const AVFrame& frame) {
  if (frame.format != AV_PIX_FMT_RGB48LE) {
    throw std::runtime_error{side + ": native HDR conversion must output RGB48LE"};
  }

  if (frame.color_range != AVCOL_RANGE_JPEG) {
    throw std::runtime_error{side + ": native HDR conversion must output full-range (pc) RGB48"};
  }

  if (frame.colorspace == AVCOL_SPC_BT2020_CL) {
    throw std::runtime_error{side + ": native HDR conversion produced BT.2020 CL" + describe_color_tags(frame)};
  }
}

}  // namespace hdr_metadata