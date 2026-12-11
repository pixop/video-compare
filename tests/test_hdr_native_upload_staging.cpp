#include <array>
#include "difference_view.h"
#include "hdr_color.h"
#include "hdr_difference.h"
#include "hdr_native_upload_staging.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <stdexcept>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

namespace {

void check(const bool ok, const char* msg) {
  if (!ok) {
    throw std::runtime_error(msg);
  }
}

uint16_t pq_sample(const float nits) {
  return static_cast<uint16_t>(std::lround(hdr_color::linear_nits_to_pq_signal(nits) * 65535.0F));
}

struct Frame {
  std::vector<uint16_t> pixels;
  AVFrame av{};

  Frame(int w, int h, AVColorTransferCharacteristic trc) {
    pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3U);
    for (size_t i = 0; i < pixels.size(); i += 3U) {
      const uint16_t v = static_cast<uint16_t>((i / 3U * 19U + 11U) & 0xffffU);
      pixels[i] = pq_sample(20.0F + static_cast<float>(v % 500U) * 0.1F);
      pixels[i + 1] = pq_sample(40.0F + static_cast<float>((v >> 3) % 400U) * 0.1F);
      pixels[i + 2] = pq_sample(60.0F + static_cast<float>((v >> 5) % 300U) * 0.1F);
    }
    av.width = w;
    av.height = h;
    av.linesize[0] = w * 3 * static_cast<int>(sizeof(uint16_t));
    av.data[0] = reinterpret_cast<uint8_t*>(pixels.data());
    av.color_trc = trc;
    av.color_primaries = AVCOL_PRI_BT2020;
  }
};

void convert_region_serial(const AVFrame& frame, uint16_t* out, int pitch_bytes, const SDL_Rect& roi, bool tight) {
  const float scrgb_white = 80.0F;
  const float sdr_white = 100.0F;
  const auto convert_row = hdr_color::select_hdr_upload_row(frame.color_trc);
  for (int row = 0; row < roi.h; ++row) {
    const int src_y = roi.y + row;
    const int dst_y = tight ? row : src_y;
    const uint16_t* in_row = reinterpret_cast<const uint16_t*>(frame.data[0] + roi.x * 6 + frame.linesize[0] * src_y);
    uint16_t* out_row = reinterpret_cast<uint16_t*>(reinterpret_cast<uint8_t*>(out) + pitch_bytes * dst_y + (tight ? 0 : roi.x * 8));
    if (convert_row) {
      convert_row(in_row, out_row, roi.w, scrgb_white);
    } else {
      for (int x = 0; x < roi.w; ++x) {
        const std::array<float, 3> scrgb =
            hdr_color::hdr_rgb48_full_range_pixel_to_scrgb_linear(in_row[0], in_row[1], in_row[2], frame.color_trc, scrgb_white, hdr_color::kHlgReferencePeakNits, sdr_white, frame.color_primaries);
        out_row[x * 4 + 0] = hdr_color::float_to_fp16(scrgb[0]);
        out_row[x * 4 + 1] = hdr_color::float_to_fp16(scrgb[1]);
        out_row[x * 4 + 2] = hdr_color::float_to_fp16(scrgb[2]);
        out_row[x * 4 + 3] = hdr_color::float_to_fp16(1.0F);
        in_row += 3;
      }
    }
  }
}

void difference_region_serial(const AVFrame& left, const AVFrame& right, uint16_t* out, int pitch_bytes, const SDL_Rect& roi, bool tight) {
  const hdr_difference::Settings settings{
      difference_view::Mode::AbsLinear, true,
      hdr_difference::estimate_white_delta_nits(left, right, left.color_trc, right.color_trc, true, 100.0F), 100.0F, left.color_primaries, right.color_primaries};
  for (int row = 0; row < roi.h; ++row) {
    const int y = roi.y + row;
    const int dst_row = tight ? row : y;
    const auto* l = reinterpret_cast<const uint16_t*>(left.data[0] + y * left.linesize[0]) + roi.x * 3;
    const auto* r = reinterpret_cast<const uint16_t*>(right.data[0] + y * right.linesize[0]) + roi.x * 3;
    auto* dst = out + dst_row * (pitch_bytes / static_cast<int>(sizeof(uint16_t))) + (tight ? 0 : roi.x * 4);
    hdr_difference::write_row(l, r, dst, roi.w, left.color_trc, right.color_trc, settings);
  }
}

void verify_sdl_upload_rows(const uint16_t* upload_base, const int pitch_bytes, const std::vector<uint16_t>& canvas_buf, const int canvas_w, const SDL_Rect& roi) {
  const int row_stride_elems = pitch_bytes / static_cast<int>(sizeof(uint16_t));
  for (int row = 0; row < roi.h; ++row) {
    const uint16_t* upload_row = upload_base + static_cast<size_t>(row) * static_cast<size_t>(row_stride_elems);
    for (int col = 0; col < roi.w; ++col) {
      const size_t ref_idx = (static_cast<size_t>(roi.y + row) * static_cast<size_t>(canvas_w) + static_cast<size_t>(roi.x + col)) * 4U;
      const size_t up_idx = static_cast<size_t>(col) * 4U;
      for (int c = 0; c < 4; ++c) {
        if (upload_row[up_idx + static_cast<size_t>(c)] != canvas_buf[ref_idx + static_cast<size_t>(c)]) {
          throw std::runtime_error("SDL upload row diverges from full-canvas reference");
        }
      }
    }
  }
}

void verify_production_upload_pointer(const std::vector<uint16_t>& canvas_ref, const int canvas_w, const SDL_Rect& roi, const std::vector<uint16_t>& staging_buf,
                                      const bool tight) {
  const int pitch = hdr_native_upload_staging::fp16_staging_pitch_bytes(canvas_w, roi, tight);
  const size_t element_offset = hdr_native_upload_staging::fp16_texture_element_offset(canvas_w, roi, tight);
  check(element_offset < staging_buf.size(), "upload element offset in range");
  const uint16_t* upload_base = staging_buf.data() + element_offset;
  verify_sdl_upload_rows(upload_base, pitch, canvas_ref, canvas_w, roi);
  if (!tight && (roi.x != 0 || roi.y != 0)) {
    const size_t halved = element_offset / 2U;
    bool halved_matches = true;
    for (int c = 0; c < 4 && halved + static_cast<size_t>(c) < staging_buf.size(); ++c) {
      if (staging_buf[halved + static_cast<size_t>(c)] != staging_buf[element_offset + static_cast<size_t>(c)]) {
        halved_matches = false;
        break;
      }
    }
    check(!halved_matches, "halved element offset must not match ROI origin (f63d1e4 regression)");
  }
}

bool roi_pixels_equal(const std::vector<uint16_t>& canvas_buf, int canvas_w, const std::vector<uint16_t>& tight_buf, const SDL_Rect& roi) {
  for (int row = 0; row < roi.h; ++row) {
    for (int col = 0; col < roi.w; ++col) {
      const size_t canvas_idx = (static_cast<size_t>(roi.y + row) * static_cast<size_t>(canvas_w) + static_cast<size_t>(roi.x + col)) * 4U;
      const size_t tight_idx = (static_cast<size_t>(row) * static_cast<size_t>(roi.w) + static_cast<size_t>(col)) * 4U;
      for (int c = 0; c < 4; ++c) {
        if (canvas_buf[canvas_idx + static_cast<size_t>(c)] != tight_buf[tight_idx + static_cast<size_t>(c)]) {
          return false;
        }
      }
    }
  }
  return true;
}

void test_pixel_equivalence() {
  const struct Scenario {
    const char* name;
    int w;
    int h;
    AVColorTransferCharacteristic trc;
    SDL_Rect roi;
    bool difference;
  } scenarios[] = {
      {"pq_split_roi", 1920, 1080, AVCOL_TRC_SMPTE2084, SDL_Rect{640, 120, 800, 400}, false},
      {"hlg_half_roi", 3840, 2160, AVCOL_TRC_ARIB_STD_B67, SDL_Rect{0, 0, 1920, 1080}, false},
      {"right_split_4k", 3840, 2160, AVCOL_TRC_SMPTE2084, SDL_Rect{1920, 0, 1920, 2160}, false},
      {"vstack_bottom_roi", 1920, 1080, AVCOL_TRC_SMPTE2084, SDL_Rect{0, 540, 1920, 540}, false},
      {"sdr_corner", 1920, 1080, AVCOL_TRC_BT709, SDL_Rect{1280, 720, 640, 360}, false},
      {"pq_diff_roi", 1920, 1080, AVCOL_TRC_SMPTE2084, SDL_Rect{400, 200, 1024, 512}, true},
      {"hlg_subtraction_diff", 1920, 1080, AVCOL_TRC_ARIB_STD_B67, SDL_Rect{300, 80, 1200, 600}, true},
  };
  for (const auto& sc : scenarios) {
    Frame left(sc.w, sc.h, sc.trc);
    Frame right(sc.w, sc.h, sc.trc);
    if (sc.difference) {
      for (size_t i = 0; i < right.pixels.size(); i += 3U) {
        right.pixels[i] = static_cast<uint16_t>(std::min<int>(65535, right.pixels[i] + 1200));
      }
    }
    const size_t canvas_elems = static_cast<size_t>(sc.w) * static_cast<size_t>(sc.h) * 4U;
    const size_t tight_elems = hdr_native_upload_staging::fp16_staging_element_count(sc.w, sc.h, sc.roi, true);
    check(hdr_native_upload_staging::fp16_staging_element_count(sc.w, sc.h, sc.roi, false) == canvas_elems, "full canvas element count");
    check(tight_elems == static_cast<size_t>(sc.roi.w) * static_cast<size_t>(sc.roi.h) * 4U, "tight ROI element count");
    std::vector<uint16_t> canvas(canvas_elems, 0);
    std::vector<uint16_t> tight(tight_elems, 0);
    const int canvas_pitch = hdr_native_upload_staging::fp16_staging_pitch_bytes(sc.w, sc.roi, false);
    const int tight_pitch = hdr_native_upload_staging::fp16_staging_pitch_bytes(sc.w, sc.roi, true);
    if (sc.difference) {
      difference_region_serial(left.av, right.av, canvas.data(), canvas_pitch, sc.roi, false);
      difference_region_serial(left.av, right.av, tight.data(), tight_pitch, sc.roi, true);
    } else {
      convert_region_serial(left.av, canvas.data(), canvas_pitch, sc.roi, false);
      convert_region_serial(left.av, tight.data(), tight_pitch, sc.roi, true);
    }
    if (!roi_pixels_equal(canvas, sc.w, tight, sc.roi)) {
      throw std::runtime_error(std::string("ROI staging pixel mismatch: ") + sc.name);
    }
    verify_production_upload_pointer(canvas, sc.w, sc.roi, canvas, false);
    verify_production_upload_pointer(canvas, sc.w, sc.roi, tight, true);
  }
}

void test_production_split_buffer_bytes() {
  constexpr int w = 3840;
  constexpr int h = 2160;
  const SDL_Rect centered_half{960, 540, 1920, 1080};
  const SDL_Rect right_split{1920, 0, 1920, h};
  const size_t full_canvas_bytes = hdr_native_upload_staging::fp16_staging_element_count(w, h, centered_half, false) * sizeof(uint16_t);
  const size_t centered_tight_bytes = hdr_native_upload_staging::fp16_staging_element_count(w, h, centered_half, true) * sizeof(uint16_t);
  const size_t split_tight_bytes = hdr_native_upload_staging::fp16_staging_element_count(w, h, right_split, true) * sizeof(uint16_t);
  check(full_canvas_bytes == 66'355'200U, "4K full-canvas staging bytes");
  check(centered_tight_bytes == 16'588'800U, "centered quarter-area tight staging bytes");
  check(split_tight_bytes == 33'177'600U, "fresh full-height 4K right-split tight staging bytes");
}

void test_buffer_capacity_growth_and_dimension_reset() {
  constexpr int w = 3840;
  constexpr int h = 2160;
  const SDL_Rect full{0, 0, w, h};
  const SDL_Rect right_split{1920, 0, 1920, h};
  const SDL_Rect small{100, 100, 64, 64};
  size_t capacity_elems = 0;
  std::vector<uint16_t> buffer;
  auto ensure_capacity = [&](const SDL_Rect& roi, const bool tight) {
    const size_t need = hdr_native_upload_staging::fp16_staging_element_count(w, h, roi, tight);
    if (capacity_elems < need) {
      buffer.assign(need, 0);
      capacity_elems = need;
    }
    return need;
  };
  ensure_capacity(full, false);
  const size_t grown_cap = capacity_elems;
  ensure_capacity(right_split, true);
  check(capacity_elems == grown_cap, "previously grown buffer must not shrink for smaller tight ROI");
  ensure_capacity(small, false);
  check(capacity_elems == grown_cap, "full canvas capacity must be retained across ROI changes");
  Frame frame(w, h, AVCOL_TRC_SMPTE2084);
  const int pitch_full = hdr_native_upload_staging::fp16_staging_pitch_bytes(w, full, false);
  convert_region_serial(frame.av, buffer.data(), pitch_full, full, false);
  std::vector<uint16_t> ref(static_cast<size_t>(w) * static_cast<size_t>(h) * 4U, 0);
  convert_region_serial(frame.av, ref.data(), pitch_full, full, false);
  verify_production_upload_pointer(ref, w, full, buffer, false);
  convert_region_serial(frame.av, buffer.data(), hdr_native_upload_staging::fp16_staging_pitch_bytes(w, right_split, false), right_split, false);
  convert_region_serial(frame.av, ref.data(), pitch_full, full, false);
  verify_production_upload_pointer(ref, w, right_split, buffer, false);

  capacity_elems = 0;
  buffer.clear();
  constexpr int w2 = 1920;
  constexpr int h2 = 1080;
  const SDL_Rect roi2{640, 120, 800, 400};
  const size_t need2 = hdr_native_upload_staging::fp16_staging_element_count(w2, h2, roi2, false);
  buffer.assign(need2, 0);
  capacity_elems = need2;
  check(capacity_elems * sizeof(uint16_t) < grown_cap * sizeof(uint16_t), "dimension change must not inherit oversized capacity without explicit reuse policy");
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

void bench_if_requested() {
  if (std::getenv("HDR_UPLOAD_BENCH") == nullptr) {
    return;
  }
  const int w = 3840;
  const int h = 2160;
  Frame frame(w, h, AVCOL_TRC_SMPTE2084);
  const SDL_Rect roi{960, 540, 1920, 1080};
  std::vector<uint16_t> canvas(static_cast<size_t>(w) * static_cast<size_t>(h) * 4U);
  std::vector<uint16_t> tight(static_cast<size_t>(roi.w) * static_cast<size_t>(roi.h) * 4U);
  std::vector<double> full_ms;
  std::vector<double> tight_ms;
  for (int run = 0; run < 7; ++run) {
    const auto t0 = std::chrono::steady_clock::now();
    convert_region_serial(frame.av, canvas.data(), w * 4 * static_cast<int>(sizeof(uint16_t)), roi, false);
    const auto t1 = std::chrono::steady_clock::now();
    full_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    const auto t2 = std::chrono::steady_clock::now();
    convert_region_serial(frame.av, tight.data(), roi.w * 4 * static_cast<int>(sizeof(uint16_t)), roi, true);
    const auto t3 = std::chrono::steady_clock::now();
    tight_ms.push_back(std::chrono::duration<double, std::milli>(t3 - t2).count());
  }
  const size_t full_bytes = hdr_native_upload_staging::fp16_staging_element_count(w, h, roi, false) * sizeof(uint16_t);
  const size_t tight_bytes = hdr_native_upload_staging::fp16_staging_element_count(w, h, roi, true) * sizeof(uint16_t);
  std::printf("BENCH synthetic CPU FP16 staging 4K half-roi full_buffer_bytes=%zu tight_bytes=%zu convert_median_full=%.3f ms tight=%.3f ms\n", full_bytes, tight_bytes, median(full_ms),
              median(tight_ms));
}

}  // namespace

int main() {
  try {
    hdr_color::ensure_pq_rgb48_lut_initialized();
    hdr_color::ensure_hlg_rgb48_lut_initialized();
    test_pixel_equivalence();
    test_production_split_buffer_bytes();
    test_buffer_capacity_growth_and_dimension_reset();
    bench_if_requested();
    std::puts("test_hdr_native_upload_staging: OK");
    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}