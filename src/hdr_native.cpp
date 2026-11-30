#include "hdr_native.h"
#include <stdexcept>
#include <string>
#include "hdr_metadata.h"
extern "C" {
#include <libavutil/pixdesc.h>
}
#include "side_aware_logger.h"
#include "string_utils.h"
#include "tone_mapping.h"

namespace hdr_native {
void validate_native_hdr_cli_options(const VideoCompareConfig& config) {
  if (!config.native_hdr) {
    return;
  }
  if (!config.use_10_bpc) {
    throw std::runtime_error{"--hdr requires --10-bpc (16-bit RGB processing path)"};
  }
  if (config.scopes.histogram || config.scopes.vectorscope) {
    throw std::runtime_error{"--hdr does not support histogram or vectorscope at launch (F3 HDR waveform only)"};
  }

  const auto reject_tone_map = [&](const InputVideo& video) {
    if (video.tone_mapping_mode != ToneMapping::Off) {
      throw std::runtime_error{video.side_description + ": --hdr requires -T off"};
    }
    if (video.boost_tone != 1.0F) {
      throw std::runtime_error{video.side_description + ": --boost-tone is not supported with --hdr"};
    }
    hdr_metadata::validate_native_cli_color_overrides(video);
  };

  reject_tone_map(config.left);
  for (const auto& right : config.right_videos) {
    reject_tone_map(right);
  }

  if (1 + config.right_videos.size() < 2) {
    throw std::runtime_error{"--hdr requires at least two inputs"};
  }
}

std::map<Side, hdr_metadata::NativeColorTags> qualify_native_inputs(const VideoCompareConfig& config, const std::map<Side, std::unique_ptr<VideoDecoder>>& decoders,
                                                                     const std::map<Side, std::unique_ptr<Demuxer>>& demuxers) {
  std::map<Side, hdr_metadata::NativeColorTags> result;
  if (!config.native_hdr) {
    return result;
  }

  const auto qualify_one = [&](const Side& side, const InputVideo& input) {
    const auto it = decoders.find(side);
    if (it == decoders.end() || !it->second) {
      throw std::runtime_error{input.side_description + ": decoder unavailable during HDR qualification"};
    }
    const auto& decoder = *it->second;
    auto tags = hdr_metadata::apply_native_color_overrides(
        {decoder.color_primaries(), decoder.color_trc(), decoder.color_space(), decoder.color_range(), decoder.pixel_format()}, input);
    const auto original = tags;
    const bool jpeg = hdr_metadata::is_still_jpeg_input(decoder.codec()->id, demuxers.at(side)->format_name());
    hdr_metadata::fill_native_comparison_color_defaults(tags, jpeg);
    hdr_metadata::validate_effective_native_hdr_tags(input.side_description, tags);
    if (original.trc != tags.trc || original.primaries != tags.primaries || original.matrix != tags.matrix || original.range != tags.range) {
      sa_log_warning(side, string_sprintf("Missing color metadata; native HDR interpretation: %s/%s/%s (%s). Explicit input tags or overrides take precedence.",
                                          av_color_space_name(tags.matrix), av_color_primaries_name(tags.primaries), av_color_transfer_name(tags.trc), av_color_range_name(tags.range)));
    }
    result.emplace(side, tags);
  };

  qualify_one(LEFT, config.left);
  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    qualify_one(Side::Right(i), config.right_videos[i]);
  }
  return result;
}

}  // namespace hdr_native