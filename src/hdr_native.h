#pragma once

#include <map>
#include <memory>
#include <string>
#include "config.h"
#include "core_types.h"
#include "hdr_metadata.h"
#include "demuxer.h"
#include "video_decoder.h"

namespace hdr_native {

void validate_native_hdr_cli_options(const VideoCompareConfig& config);
std::map<Side, hdr_metadata::NativeColorTags> qualify_native_inputs(const VideoCompareConfig& config, const std::map<Side, std::unique_ptr<VideoDecoder>>& decoders,
                                                                    const std::map<Side, std::unique_ptr<Demuxer>>& demuxers);
}  // namespace hdr_native