#include "hdr_metadata.h"
#include <cstdlib>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

int fail(const std::string& msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

int expect_throw(const std::function<void()>& fn) {
  try {
    fn();
    return fail("expected exception");
  } catch (const std::exception&) {
    return EXIT_SUCCESS;
  }
}

}  // namespace

int main() {
  InputVideo video;
  video.side_description = "Test";

  video.color_trc = "bt2020-10";
  if (expect_throw([&] { hdr_metadata::validate_native_cli_color_overrides(video); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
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
  if (effective.trc != AVCOL_TRC_ARIB_STD_B67 || effective.range != AVCOL_RANGE_JPEG ||
      effective.primaries != good.primaries || effective.matrix != good.matrix ||
      effective.pixel_format != good.pixel_format) {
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
  if (video_default.trc != AVCOL_TRC_BT709 || video_default.primaries != AVCOL_PRI_BT709 ||
      video_default.matrix != AVCOL_SPC_BT709 || video_default.range != AVCOL_RANGE_MPEG) {
    return EXIT_FAILURE;
  }
  auto jpeg_default = missing;
  jpeg_default.pixel_format = AV_PIX_FMT_YUVJ444P;
  jpeg_default.matrix = AVCOL_SPC_BT470BG;
  hdr_metadata::fill_native_comparison_color_defaults(jpeg_default, true);
  if (jpeg_default.trc != AVCOL_TRC_IEC61966_2_1 || jpeg_default.primaries != AVCOL_PRI_BT709 ||
      jpeg_default.matrix != AVCOL_SPC_BT470BG || jpeg_default.range != AVCOL_RANGE_JPEG ||
      !hdr_metadata::is_still_jpeg_input(AV_CODEC_ID_MJPEG, "image2") || hdr_metadata::is_still_jpeg_input(AV_CODEC_ID_MJPEG, "mov,mp4,m4a")) {
    return EXIT_FAILURE;
  }
  hdr_metadata::validate_effective_native_hdr_tags("JPEG", jpeg_default);
  auto unknown_wide = missing;
  unknown_wide.primaries = AVCOL_PRI_BT2020;
  hdr_metadata::fill_native_comparison_color_defaults(unknown_wide, false);
  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Wide gamut", unknown_wide); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  auto override_tags = good;
  override_tags.range = AVCOL_RANGE_JPEG;
  hdr_metadata::fill_native_comparison_color_defaults(override_tags, false);
  if (override_tags.trc != good.trc || override_tags.matrix != good.matrix || override_tags.primaries != good.primaries ||
      override_tags.range != AVCOL_RANGE_JPEG) {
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
  auto mismatch = sdr;
  mismatch.matrix = AVCOL_SPC_BT2020_NCL;
  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Left", mismatch); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }


  hdr_metadata::NativeColorTags cl = good;
  cl.matrix = AVCOL_SPC_BT2020_CL;
  if (expect_throw([&] { hdr_metadata::validate_effective_native_hdr_tags("Left", cl); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  video.color_space = "bt2020c";
  if (expect_throw([&] { hdr_metadata::validate_native_cli_color_overrides(video); }) != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_metadata: OK\n";
  return EXIT_SUCCESS;
}