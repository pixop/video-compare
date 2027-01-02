#include <cstdlib>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include "hdr_metadata.h"

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

int expect_throw(const std::function<void()>& fn, const std::string& expected = {}) {
  try {
    fn();
    return fail("expected exception");
  } catch (const std::exception& e) {
    if (std::string(e.what()).find(expected) == std::string::npos) {
      return fail(std::string("unexpected diagnostic: ") + e.what());
    }

    return EXIT_SUCCESS;
  }
}

}  // namespace

int main() {
  InputVideo video;
  video.side_description = "Test";

  // Accept both FFmpeg's stream names and the encoder's gamma aliases.
  const struct {
    const char* transfer;
    const char* primaries;
    AVColorTransferCharacteristic trc;
    AVColorPrimaries gamut;
    AVColorSpace matrix;
  } inputs[] = {
      {"bt2020-10", "", AVCOL_TRC_BT2020_10, AVCOL_PRI_BT2020, AVCOL_SPC_BT2020_NCL},
      {"bt2020-12", "bt2020", AVCOL_TRC_BT2020_12, AVCOL_PRI_BT2020, AVCOL_SPC_BT2020_NCL},
      {"bt709", "bt2020", AVCOL_TRC_BT709, AVCOL_PRI_BT2020, AVCOL_SPC_BT2020_NCL},
      {"bt470m", "bt709", AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709, AVCOL_SPC_BT709},
      {"gamma22", "bt709", AVCOL_TRC_GAMMA22, AVCOL_PRI_BT709, AVCOL_SPC_BT709},
      {"gamma28", "bt709", AVCOL_TRC_GAMMA28, AVCOL_PRI_BT709, AVCOL_SPC_BT709},
      {"linear", "bt2020", AVCOL_TRC_LINEAR, AVCOL_PRI_BT2020, AVCOL_SPC_BT2020_NCL},
      {"iec61966-2-1", "smpte432", AVCOL_TRC_IEC61966_2_1, AVCOL_PRI_SMPTE432, AVCOL_SPC_BT709},
      {"linear", "smpte432", AVCOL_TRC_LINEAR, AVCOL_PRI_SMPTE432, AVCOL_SPC_BT709},
  };

  for (const auto& input : inputs) {
    video.color_trc = input.transfer;
    video.color_primaries = input.primaries;
    hdr_metadata::validate_native_cli_color_overrides(video);

    for (const auto format : {AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_RGB48LE}) {
      auto tags = hdr_metadata::apply_native_color_overrides({}, video);
      tags.pixel_format = format;
      hdr_metadata::fill_native_comparison_color_defaults(tags, false);

      const bool rgb = format == AV_PIX_FMT_RGB48LE;

      if (tags.trc != input.trc || tags.primaries != input.gamut || tags.matrix != (rgb ? AVCOL_SPC_RGB : input.matrix) || tags.range != (rgb ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG) || hdr_metadata::is_native_hdr_transfer(tags.trc)) {
        return fail(std::string("wrong SDR tags for ") + input.transfer);
      }

      hdr_metadata::validate_effective_native_hdr_tags("Right", tags);
    }
  }

  video.color_trc = "smpte2084";
  video.color_space = "bt2020nc";
  video.color_primaries = "bt2020";

  hdr_metadata::validate_native_cli_color_overrides(video);

  hdr_metadata::NativeColorTags good;
  good.trc = AVCOL_TRC_SMPTE2084;
  good.primaries = AVCOL_PRI_BT2020;
  good.matrix = AVCOL_SPC_BT2020_NCL;
  good.pixel_format = AV_PIX_FMT_YUV420P10LE;

  hdr_metadata::validate_effective_native_hdr_tags("Left", good);

  InputVideo overrides;
  overrides.color_range = "full";
  overrides.color_trc = "arib-std-b67";

  const auto effective = hdr_metadata::apply_native_color_overrides(good, overrides);

  if (effective.trc != AVCOL_TRC_ARIB_STD_B67 || effective.range != AVCOL_RANGE_JPEG || effective.primaries != good.primaries || effective.matrix != good.matrix || effective.pixel_format != good.pixel_format) {
    std::fprintf(stderr, "FAIL color overrides must replace only specified fields\n");
    return EXIT_FAILURE;
  }

  hdr_metadata::NativeColorTags hlg = good;
  hlg.trc = AVCOL_TRC_ARIB_STD_B67;

  hdr_metadata::validate_effective_native_hdr_tags("Left", hlg);

  auto sdr = good;
  sdr.primaries = AVCOL_PRI_BT709;
  sdr.trc = AVCOL_TRC_BT709;
  sdr.matrix = AVCOL_SPC_BT709;

  hdr_metadata::validate_effective_native_hdr_tags("Left", sdr);
  hdr_metadata::NativeColorTags missing;
  missing.pixel_format = AV_PIX_FMT_YUV420P;

  auto video_default = missing;
  hdr_metadata::fill_native_comparison_color_defaults(video_default, false);

  if (video_default.trc != AVCOL_TRC_BT709 || video_default.primaries != AVCOL_PRI_BT709 || video_default.matrix != AVCOL_SPC_BT709 || video_default.range != AVCOL_RANGE_MPEG) {
    return EXIT_FAILURE;
  }

  auto jpeg_default = missing;
  jpeg_default.pixel_format = AV_PIX_FMT_YUVJ444P;
  jpeg_default.matrix = AVCOL_SPC_BT470BG;

  hdr_metadata::fill_native_comparison_color_defaults(jpeg_default, true);

  if (jpeg_default.trc != AVCOL_TRC_IEC61966_2_1 || jpeg_default.primaries != AVCOL_PRI_BT709 || jpeg_default.matrix != AVCOL_SPC_BT470BG || jpeg_default.range != AVCOL_RANGE_JPEG ||
      !hdr_metadata::is_still_jpeg_input(AV_CODEC_ID_MJPEG, "image2") || hdr_metadata::is_still_jpeg_input(AV_CODEC_ID_MJPEG, "mov,mp4,m4a")) {
    return EXIT_FAILURE;
  }

  hdr_metadata::validate_effective_native_hdr_tags("JPEG", jpeg_default);

  auto p3_jpeg = missing;
  p3_jpeg.primaries = AVCOL_PRI_SMPTE432;
  p3_jpeg.pixel_format = AV_PIX_FMT_YUVJ444P;
  hdr_metadata::fill_native_comparison_color_defaults(p3_jpeg, true);

  if (p3_jpeg.trc != AVCOL_TRC_IEC61966_2_1 || p3_jpeg.matrix != AVCOL_SPC_SMPTE170M || p3_jpeg.range != AVCOL_RANGE_JPEG) {
    return fail("Display P3 JPEG defaults");
  }

  hdr_metadata::validate_effective_native_hdr_tags("JPEG", p3_jpeg);

  for (const auto primaries : {AVCOL_PRI_BT2020, AVCOL_PRI_SMPTE432}) {
    auto unknown_wide = missing;
    unknown_wide.primaries = primaries;
    hdr_metadata::fill_native_comparison_color_defaults(unknown_wide, false);

    if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Wide gamut", unknown_wide); }, "--color-trc") != EXIT_SUCCESS) {
      return EXIT_FAILURE;
    }
  }

  auto override_tags = good;
  override_tags.range = AVCOL_RANGE_JPEG;

  hdr_metadata::fill_native_comparison_color_defaults(override_tags, false);

  if (override_tags.trc != good.trc || override_tags.matrix != good.matrix || override_tags.primaries != good.primaries || override_tags.range != AVCOL_RANGE_JPEG) {
    return EXIT_FAILURE;
  }

  auto pal = missing;
  pal.primaries = AVCOL_PRI_BT470BG;
  pal.matrix = AVCOL_SPC_BT470BG;
  pal.trc = AVCOL_TRC_SMPTE170M;

  hdr_metadata::fill_native_comparison_color_defaults(pal, false);
  hdr_metadata::validate_effective_native_hdr_tags("PAL", pal);

  auto ntsc = pal;
  ntsc.primaries = AVCOL_PRI_SMPTE170M;
  ntsc.matrix = AVCOL_SPC_SMPTE170M;

  hdr_metadata::validate_effective_native_hdr_tags("NTSC", ntsc);
  ntsc.primaries = AVCOL_PRI_UNSPECIFIED;

  hdr_metadata::fill_native_comparison_color_defaults(ntsc, false);

  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Ambiguous SD", ntsc); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  auto unsupported = sdr;
  unsupported.trc = AVCOL_TRC_LOG;

  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Right", unsupported); }, "Right: --hdr unsupported transfer (transfer=log100, primaries=bt709, matrix=bt709)") != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  auto cinema = sdr;
  cinema.primaries = AVCOL_PRI_SMPTE431;
  cinema.trc = AVCOL_TRC_IEC61966_2_1;

  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Left", cinema); }, "transfer=iec61966-2-1, primaries=smpte431, matrix=bt709") != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  auto mismatch = sdr;
  mismatch.matrix = AVCOL_SPC_BT2020_NCL;

  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Left", mismatch); }, "transfer=bt709, primaries=bt709, matrix=bt2020nc") != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  hdr_metadata::NativeColorTags cl = good;
  cl.matrix = AVCOL_SPC_BT2020_CL;

  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Left", cl); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  cl.trc = AVCOL_TRC_BT2020_12;

  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Right", cl); }, "transfer=bt2020-12, primaries=bt2020, matrix=bt2020c") != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  for (const auto trc : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67}) {
    auto invalid_hdr = good;
    invalid_hdr.primaries = AVCOL_PRI_SMPTE432;
    invalid_hdr.trc = trc;

    if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Left", invalid_hdr); }, "primaries=smpte432") != EXIT_SUCCESS) {
      return EXIT_FAILURE;
    }
  }

  video.color_space = "bt2020c";

  if (expect_throw([&] { hdr_metadata::validate_native_cli_color_overrides(video); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_metadata: OK\n";
  return EXIT_SUCCESS;
}