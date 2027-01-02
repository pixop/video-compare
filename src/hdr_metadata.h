#pragma once

#include <string>
#include "config.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixfmt.h>
}

namespace hdr_metadata {

struct NativeColorTags {
  AVColorPrimaries primaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
  AVColorSpace matrix{AVCOL_SPC_UNSPECIFIED};
  AVColorRange range{AVCOL_RANGE_UNSPECIFIED};
  AVPixelFormat pixel_format{AV_PIX_FMT_NONE};
};

NativeColorTags apply_native_color_overrides(NativeColorTags tags, const InputVideo& input);
void validate_native_cli_color_overrides(const InputVideo& input);
bool is_native_hdr_transfer(AVColorTransferCharacteristic trc);
bool is_native_comparison_transfer(AVColorTransferCharacteristic trc);
bool is_still_jpeg_input(AVCodecID codec, const std::string& demuxer_name);
void fill_native_comparison_color_defaults(NativeColorTags& tags, bool jpeg_still);
void validate_effective_native_hdr_tags(const std::string& side, const NativeColorTags& tags);
std::string describe_color_tags(const AVFrame& frame);
void validate_hdr_filtered_frame(const std::string& side, const AVFrame& frame);
void validate_hdr_converted_frame(const std::string& side, const AVFrame& frame);

}  // namespace hdr_metadata