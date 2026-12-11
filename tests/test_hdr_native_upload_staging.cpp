#include "difference_view.h"
#include "hdr_color.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_native_upload_staging.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

struct UploadCtxHolder {
  hdr_color::SdrUploadLut lut;
  hdr_native_fp16_upload::UploadContext ctx;
  UploadCtxHolder() {
    ctx.diff_mode = difference_view::Mode::AbsLinear;
    ctx.diff_luma_only = true;
    ctx.sdr_lut = &lut;
  }
};

void verify_sdl_upload_rows(const uint16_t* upload_base, const int pitch_bytes, const uint16_t* canvas_ref, const int canvas_w, const SDL_Rect& roi) {
  const int row_stride_elems = pitch_bytes / static_cast<int>(sizeof(uint16_t));
  for (int row = 0; row < roi.h; ++row) {
    const uint16_t* upload_row = upload_base + static_cast<size_t>(row) * static_cast<size_t>(row_stride_elems);
    for (int col = 0; col < roi.w; ++col) {
      const size_t ref_idx = (static_cast<size_t>(roi.y + row) * static_cast<size_t>(canvas_w) + static_cast<size_t>(roi.x + col)) * 4U;
      const size_t up_idx = static_cast<size_t>(col) * 4U;
      for (int c = 0; c < 4; ++c) {
        if (upload_row[up_idx + static_cast<size_t>(c)] != canvas_ref[ref_idx + static_cast<size_t>(c)]) {
          throw std::runtime_error("SDL upload row diverges from full-canvas reference");
        }
      }
    }
  }
}

void verify_production_upload_view(const hdr_native_fp16_upload::UploadView& view, const uint16_t* canvas_ref, const int canvas_w, const SDL_Rect& roi, const bool tight) {
  check(view.buffer_base + view.element_offset == view.upload_pixels, "upload pixel pointer must match element offset");
  check(view.element_offset == hdr_native_upload_staging::fp16_texture_element_offset(canvas_w, roi, tight), "element offset must match production helper");
  check(view.pitch_bytes == hdr_native_upload_staging::fp16_staging_pitch_bytes(canvas_w, roi, tight), "pitch must match production helper");
  verify_sdl_upload_rows(view.upload_pixels, view.pitch_bytes, canvas_ref, canvas_w, roi);
  if (!tight && (roi.x != 0 || roi.y != 0)) {
    const size_t halved = view.element_offset / 2U;
    bool halved_matches = true;
    for (int c = 0; c < 4; ++c) {
      if (view.buffer_base[halved + static_cast<size_t>(c)] != view.upload_pixels[static_cast<size_t>(c)]) {
        halved_matches = false;
        break;
      }
    }
    check(!halved_matches, "halved element offset must not match ROI origin (f63d1e4 regression)");
  }
}

void test_production_upload_fixture(const int w, const int h, const AVColorTransferCharacteristic trc, const SDL_Rect& roi, const bool difference, const char* name) {
  Frame left(w, h, trc);
  Frame right(w, h, trc);
  if (difference) {
    for (size_t i = 0; i < right.pixels.size(); i += 3U) {
      right.pixels[i] = static_cast<uint16_t>(std::min<int>(65535, right.pixels[i] + 1200));
    }
  }
  UploadCtxHolder holder;
  const SDL_Rect full{0, 0, w, h};
  hdr_native_fp16_upload::StagingBuffer ref_owner;
  const auto ref_view = hdr_native_fp16_upload::stage_region(ref_owner, w, h, left.av, full, false, holder.ctx, difference ? &right.av : nullptr);
  const uint16_t* canvas_ref = ref_view.buffer_base;
  hdr_native_fp16_upload::StagingBuffer owner;
  for (const bool tight : {false, true}) {
    const auto view = hdr_native_fp16_upload::stage_region(owner, w, h, left.av, roi, tight, holder.ctx, difference ? &right.av : nullptr);
    verify_production_upload_view(view, canvas_ref, w, roi, tight);
  }
  (void)name;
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
    const size_t canvas_elems = static_cast<size_t>(sc.w) * static_cast<size_t>(sc.h) * 4U;
    const size_t tight_elems = hdr_native_upload_staging::fp16_staging_element_count(sc.w, sc.h, sc.roi, true);
    check(hdr_native_upload_staging::fp16_staging_element_count(sc.w, sc.h, sc.roi, false) == canvas_elems, "full canvas element count");
    check(tight_elems == static_cast<size_t>(sc.roi.w) * static_cast<size_t>(sc.roi.h) * 4U, "tight ROI element count");
    test_production_upload_fixture(sc.w, sc.h, sc.trc, sc.roi, sc.difference, sc.name);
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
  UploadCtxHolder holder;
  hdr_native_fp16_upload::StagingBuffer owner;
  Frame frame(w, h, AVCOL_TRC_SMPTE2084);

  const size_t full_need = hdr_native_upload_staging::fp16_staging_element_count(w, h, full, false);
  hdr_native_fp16_upload::stage_region(owner, w, h, frame.av, full, false, holder.ctx);
  const size_t grown_cap = owner.capacity();
  hdr_native_fp16_upload::stage_region(owner, w, h, frame.av, right_split, true, holder.ctx);
  check(owner.capacity() == grown_cap, "previously grown buffer must not shrink for smaller tight ROI");
  hdr_native_fp16_upload::stage_region(owner, w, h, frame.av, small, false, holder.ctx);
  check(owner.capacity() == grown_cap, "full canvas capacity must be retained across ROI changes");

  hdr_native_fp16_upload::StagingBuffer ref_owner;
  const auto ref = hdr_native_fp16_upload::stage_region(ref_owner, w, h, frame.av, full, false, holder.ctx);
  verify_production_upload_view(ref, ref.buffer_base, w, full, false);
  const auto split = hdr_native_fp16_upload::stage_region(owner, w, h, frame.av, right_split, false, holder.ctx);
  verify_production_upload_view(split, ref.buffer_base, w, right_split, false);

  owner.reset_dimensions();
  constexpr int w2 = 1920;
  constexpr int h2 = 1080;
  Frame frame2(w2, h2, AVCOL_TRC_SMPTE2084);
  const SDL_Rect roi2{640, 120, 800, 400};
  const size_t need2 = hdr_native_upload_staging::fp16_staging_element_count(w2, h2, roi2, false);
  hdr_native_fp16_upload::stage_region(owner, w2, h2, frame2.av, roi2, false, holder.ctx);
  check(owner.capacity() == need2, "dimension reset must drop oversized capacity");
  check(owner.capacity() * sizeof(uint16_t) < grown_cap * sizeof(uint16_t), "dimension change must not inherit oversized capacity");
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
  UploadCtxHolder holder;
  hdr_native_fp16_upload::StagingBuffer owner;
  std::vector<double> full_ms;
  std::vector<double> tight_ms;
  for (int run = 0; run < 7; ++run) {
    const auto t0 = std::chrono::steady_clock::now();
    hdr_native_fp16_upload::stage_region(owner, w, h, frame.av, roi, false, holder.ctx);
    const auto t1 = std::chrono::steady_clock::now();
    full_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    const auto t2 = std::chrono::steady_clock::now();
    hdr_native_fp16_upload::stage_region(owner, w, h, frame.av, roi, true, holder.ctx);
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