#include <SDL3/SDL_rect.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <vector>
#include "difference_view.h"
#include "hdr_color.h"
#include "hdr_native_fp16_upload.h"
#include "hdr_native_upload_staging.h"
#include "row_workers.h"
#include "split_texture_upload_cache.h"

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

template <size_t N>
std::array<uint16_t, N> pq_ramp(const float base_nits) {
  std::array<uint16_t, N> samples{};

  for (size_t i = 0; i < N; ++i) {
    samples[i] = pq_sample(base_nits + static_cast<float>(i) * 0.1F);
  }

  return samples;
}

struct Frame {
  std::vector<uint16_t> pixels;
  AVFrame av{};

  Frame(int w, int h, AVColorTransferCharacteristic trc) {
    // The 4K fixtures reuse the same 1,200 channel levels across all frames.
    static const auto red = pq_ramp<500>(20.0F);
    static const auto green = pq_ramp<400>(40.0F);
    static const auto blue = pq_ramp<300>(60.0F);

    pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3U);

    for (size_t i = 0; i < pixels.size(); i += 3U) {
      const uint16_t v = static_cast<uint16_t>((i / 3U * 19U + 11U) & 0xffffU);
      pixels[i] = red[v % red.size()];
      pixels[i + 1] = green[(v >> 3) % green.size()];
      pixels[i + 2] = blue[(v >> 5) % blue.size()];
    }

    av.width = w;
    av.height = h;
    av.linesize[0] = w * 3 * static_cast<int>(sizeof(uint16_t));
    av.data[0] = reinterpret_cast<uint8_t*>(pixels.data());
    av.color_trc = trc;
    av.color_primaries = AVCOL_PRI_BT2020;
  }
};

void test_frame_samples() {
  // One complete period of the 16-bit fixture pattern.
  const Frame frame(256, 256, AVCOL_TRC_SMPTE2084);

  for (size_t pixel = 0; pixel < 65536; ++pixel) {
    const uint16_t v = static_cast<uint16_t>(pixel * 19U + 11U);
    const auto* rgb = frame.pixels.data() + 3 * pixel;

    check(rgb[0] == pq_sample(20.0F + static_cast<float>(v % 500U) * 0.1F), "red PQ ramp mismatch");
    check(rgb[1] == pq_sample(40.0F + static_cast<float>((v >> 3) % 400U) * 0.1F), "green PQ ramp mismatch");
    check(rgb[2] == pq_sample(60.0F + static_cast<float>((v >> 5) % 300U) * 0.1F), "blue PQ ramp mismatch");
  }
}

struct UploadCtxHolder {
  RowWorkers workers;
  hdr_color::SdrUploadLut lut;
  hdr_native_fp16_upload::UploadContext ctx;

  explicit UploadCtxHolder(int threads = 1) : workers(threads) {
    ctx.diff_mode = difference_view::Mode::AbsLinear;
    ctx.diff_luma_only = true;
    ctx.sdr_lut = &lut;
    ctx.row_workers = &workers;
  }
};

constexpr uint16_t kTestStagingSentinel = 0xBADDU;

void prefill_new_staging_growth(hdr_native_fp16_upload::StagingBuffer& staging, const size_t staging_elements) {
  const size_t capacity_before = staging.capacity();
  uint16_t* base = staging.ensure(staging_elements);

  if (staging.capacity() > capacity_before) {
    std::fill_n(base, staging_elements, kTestStagingSentinel);
  }
}

using ProductionUpload = hdr_native_fp16_upload::PreparedTextureUpload;

ProductionUpload production_texture_upload_checked(
    hdr_native_fp16_upload::StagingBuffer& staging,
    const int canvas_w,
    const int canvas_h,
    const AVFrame& frame,
    const SDL_Rect& roi,
    const SDL_Rect& texture_rect,
    const bool tight_roi,
    hdr_native_fp16_upload::UploadContext& ctx,
    const AVFrame* subtract_from,
    const bool prefill_sentinel) {
  const size_t staging_elements = hdr_native_upload_staging::fp16_staging_element_count(canvas_w, canvas_h, roi, tight_roi);

  if (prefill_sentinel) {
    prefill_new_staging_growth(staging, staging_elements);
  }

  const auto prepared = hdr_native_fp16_upload::prepare_texture_upload(staging, canvas_w, canvas_h, frame, roi, texture_rect, tight_roi, ctx, subtract_from);
  check(SDL_RectsEqual(&prepared.sdl.destination, &texture_rect), "prepare_texture_upload must set SDL destination from texture_rect");
  check(!SDL_RectsEqual(&prepared.sdl.destination, &roi) || SDL_RectsEqual(&texture_rect, &roi), "stacked upload must not substitute source ROI for texture destination");
  check(prepared.sdl.pixels == prepared.staged.upload_pixels, "update_texture pixels must match staged upload pointer");
  check(prepared.sdl.pitch_bytes == prepared.staged.pitch_bytes, "update_texture pitch must match staged upload pitch");

  return prepared;
}

const uint16_t* build_canvas_reference(const int w, const int h, const Frame& left, const Frame* right, UploadCtxHolder& holder, hdr_native_fp16_upload::StagingBuffer& ref_owner) {
  const SDL_Rect full{0, 0, w, h};
  const AVFrame* subtract = right != nullptr ? &right->av : nullptr;

  const auto ref_upload = production_texture_upload_checked(ref_owner, w, h, left.av, full, full, false, holder.ctx, subtract, false);

  return ref_upload.staged.buffer_base;
}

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

void verify_fp16_offset_not_halved(const hdr_native_fp16_upload::UploadView& view, const int canvas_w, const SDL_Rect& roi) {
  const size_t expected = hdr_native_upload_staging::fp16_texture_element_offset(canvas_w, roi, false);
  check(view.element_offset == expected, "upload element offset must match production helper");
  check(view.buffer_base + expected == view.upload_pixels, "upload pointer must use element offset, not raw base");

  if (roi.x == 0) {
    return;
  }

  const size_t defective_halved = expected / 2U;
  check(defective_halved != expected, "halved-offset regression guard needs distinct indices");
  check(view.buffer_base + defective_halved != view.upload_pixels, "f63d1e4 halved element offset must not be the SDL upload base");
}

void test_fp16_halved_offset_regression_on_fresh_buffer() {
  constexpr int w = 3840;
  constexpr int h = 2160;

  const SDL_Rect right_split{1920, 0, 1920, h};
  Frame frame(w, h, AVCOL_TRC_SMPTE2084);
  UploadCtxHolder holder;
  hdr_native_fp16_upload::StagingBuffer fresh;

  const auto produced = production_texture_upload_checked(fresh, w, h, frame.av, right_split, right_split, false, holder.ctx, nullptr, true);
  const auto& view = produced.staged;
  const size_t expected = hdr_native_upload_staging::fp16_texture_element_offset(w, right_split, false);

  const size_t defective_halved = expected / 2U;
  check(view.element_offset == expected, "right-split upload must use full element offset");
  check(view.buffer_base + defective_halved != view.upload_pixels, "f63d1e4 must not halve the element offset");
  check(view.buffer_base[defective_halved] == kTestStagingSentinel, "halved-offset site must remain test-sentinel on a fresh buffer");
}

void verify_production_upload_view(const ProductionUpload& produced, const uint16_t* canvas_ref, const int canvas_w, const SDL_Rect& roi, const SDL_Rect& texture_destination, const bool tight) {
  check(SDL_RectsEqual(&produced.sdl.destination, &texture_destination), "SDL upload destination must match production texture_rect");
  check(produced.sdl.pixels == produced.staged.upload_pixels, "SDL upload must use staged pixel pointer");

  const auto& view = produced.staged;
  check(view.buffer_base + view.element_offset == view.upload_pixels, "upload pixel pointer must match element offset");
  check(view.pitch_bytes == hdr_native_upload_staging::fp16_staging_pitch_bytes(canvas_w, roi, tight), "pitch must match production helper");

  if (tight) {
    check(view.element_offset == 0U, "tight staging upload must start at buffer base");
  } else {
    verify_fp16_offset_not_halved(view, canvas_w, roi);
  }

  verify_sdl_upload_rows(produced.sdl.pixels, produced.sdl.pitch_bytes, canvas_ref, canvas_w, roi);
}

void test_production_upload_fixture(const int w, const int h, const AVColorTransferCharacteristic trc, const SDL_Rect& roi, const bool difference, const SDL_Rect* texture_rect) {
  Frame left(w, h, trc);
  Frame right(w, h, trc);

  if (difference) {
    for (size_t i = 0; i < right.pixels.size(); i += 3U) {
      right.pixels[i] = static_cast<uint16_t>(std::min<int>(65535, right.pixels[i] + 1200));
    }
  }

  UploadCtxHolder holder;
  hdr_native_fp16_upload::StagingBuffer ref_owner;

  const uint16_t* canvas_ref = build_canvas_reference(w, h, left, difference ? &right : nullptr, holder, ref_owner);
  const SDL_Rect texture_destination = texture_rect != nullptr ? *texture_rect : roi;

  if (texture_rect != nullptr) {
    check(!SDL_RectsEqual(texture_rect, &roi), "stacked upload must use a texture destination distinct from the source ROI");
    check(texture_destination.y != roi.y, "VStack-style upload must offset the texture destination, not the source ROI");
  }

  hdr_native_fp16_upload::StagingBuffer owner;

  for (const bool tight : {false, true}) {
    const auto produced = production_texture_upload_checked(owner, w, h, left.av, roi, texture_destination, tight, holder.ctx, difference ? &right.av : nullptr, false);
    verify_production_upload_view(produced, canvas_ref, w, roi, texture_destination, tight);
  }
}

void test_split_uploads() {
  using namespace hdr_native_fp16_upload;

  constexpr int w = 267, h = 47;
  Frame left(w + 3, h, AVCOL_TRC_SMPTE2084);
  Frame right(w + 5, h, AVCOL_TRC_ARIB_STD_B67);

  left.av.width = right.av.width = w;  // Different pitches and non-vector-aligned splits.

  UploadCtxHolder holder(3);
  StagingBuffer combined, reference;

  for (int pass = 0; pass < 3; ++pass) {
    if (pass == 1) {
      left.av.color_trc = AVCOL_TRC_BT709;
      right.av.color_trc = AVCOL_TRC_IEC61966_2_1;
      left.av.color_primaries = right.av.color_primaries = AVCOL_PRI_BT709;
    } else if (pass == 2) {
      left.av.color_trc = AVCOL_TRC_SMPTE170M;
      left.av.color_primaries = AVCOL_PRI_SMPTE170M;

      right.av.color_trc = AVCOL_TRC_SMPTE2084;
      right.av.color_primaries = AVCOL_PRI_BT2020;
    }

    for (bool difference : {false, true}) {
      for (int split : {1, 127, 128, 129, w - 1}) {
        const int pitch = w * 4 + 12;  // 16-bit lanes, including padding.
        std::vector<uint16_t> output(pitch * h, kTestStagingSentinel);

        convert_split(left.av, right.av, split, output.data(), pitch * sizeof(uint16_t), holder.ctx, difference);

        const SDL_Rect full{0, 0, w, h};

        stage_region(reference, w, h, left.av, {0, 0, split, h}, false, holder.ctx);
        const auto ref = stage_region(reference, w, h, right.av, {split, 0, w - split, h}, false, holder.ctx, difference ? &left.av : nullptr);
        verify_sdl_upload_rows(output.data(), pitch * sizeof(uint16_t), ref.buffer_base, w, full);

        for (int y = 0; y < h; ++y) {
          for (int i = w * 4; i < pitch; ++i) {
            check(output[y * pitch + i] == kTestStagingSentinel, "HDR split overwrote row padding");
          }
        }
      }
    }
  }

  // Include one-column moves, reversals, a frame change on just one side and a swap.
  left.av.color_trc = AVCOL_TRC_ARIB_STD_B67;
  left.av.color_primaries = AVCOL_PRI_BT2020;

  for (bool tight : {false, true}) {
    SplitTextureUploadCache cache;
    cache.reset(w);

    std::vector<uint16_t> texture(w * h * 4, kTestStagingSentinel);

    const AVFrame* l = &left.av;
    const AVFrame* r = &right.av;

    std::string left_key = "0:0";

    for (int split : {0, 128, 129, 128, 128, 130, 131, w, 37, 0}) {
      if (split == 130) {
        left.pixels[0] ^= 0xffff;
        left_key = "1:0";
      }

      if (split == 37) {
        std::swap(l, r);
      }

      cache.set_frames(l, left_key, r, "0:0");

      const auto copy = [&](const AVFrame& frame, int begin, int end) {
        const SDL_Rect roi{begin, 0, end - begin, h};
        const auto upload = prepare_texture_upload(combined, w, h, frame, roi, roi, tight, holder.ctx).sdl;

        for (int y = 0; y < h; ++y) {
          std::copy_n(upload.pixels + y * (upload.pitch_bytes / 2), 4 * roi.w, texture.data() + (y * w + begin) * 4);
        }
      };

      if (cache.needs_left_upload(split)) {
        copy(*l, cache.left_valid_end(), split);
        cache.left_uploaded(split);
      }

      if (cache.needs_right_upload(split)) {
        copy(*r, split, cache.right_valid_start());
        cache.right_uploaded(split);
      }

      if (split > 0) {
        stage_region(reference, w, h, *l, {0, 0, split, h}, false, holder.ctx);
      }

      if (split < w) {
        stage_region(reference, w, h, *r, {split, 0, w - split, h}, false, holder.ctx);
      }

      check(std::equal(texture.begin(), texture.end(), reference.data.get()), "HDR strips must match full redraws");
    }
  }
}

void test_small_canvas_stacked_upload_boundary() {
  constexpr int w = 640;
  constexpr int h = 480;

  const SDL_Rect roi{48, 32, 320, 180};
  const SDL_Rect texture_destination{48, 240, 320, 180};

  check(roi.x != 0 && roi.y != 0, "small fixture must use nonzero source ROI origin");
  check(!SDL_RectsEqual(&texture_destination, &roi), "stacked destination must differ from source ROI");

  Frame frame(w, h, AVCOL_TRC_SMPTE2084);
  UploadCtxHolder holder;
  hdr_native_fp16_upload::StagingBuffer ref_owner;

  const uint16_t* canvas_ref = build_canvas_reference(w, h, frame, nullptr, holder, ref_owner);
  hdr_native_fp16_upload::StagingBuffer owner;

  for (const bool tight : {false, true}) {
    const auto produced = production_texture_upload_checked(owner, w, h, frame.av, roi, texture_destination, tight, holder.ctx, nullptr, false);
    verify_production_upload_view(produced, canvas_ref, w, roi, texture_destination, tight);
  }
}

void test_pixel_equivalence() {
  const struct Scenario {
    const char* name;
    int w;
    int h;
    AVColorTransferCharacteristic trc;
    SDL_Rect roi;
    bool difference;
    const SDL_Rect* texture_rect;
  } scenarios[] = {
      {"pq_split_roi", 1920, 1080, AVCOL_TRC_SMPTE2084, SDL_Rect{640, 120, 800, 400}, false, nullptr},
      {"hlg_half_roi", 3840, 2160, AVCOL_TRC_ARIB_STD_B67, SDL_Rect{0, 0, 1920, 1080}, false, nullptr},
      {"right_split_4k", 3840, 2160, AVCOL_TRC_SMPTE2084, SDL_Rect{1920, 0, 1920, 2160}, false, nullptr},
      {"sdr_corner", 1920, 1080, AVCOL_TRC_BT709, SDL_Rect{1280, 720, 640, 360}, false, nullptr},
      {"pq_diff_roi", 1920, 1080, AVCOL_TRC_SMPTE2084, SDL_Rect{400, 200, 1024, 512}, true, nullptr},
      {"hlg_subtraction_diff", 1920, 1080, AVCOL_TRC_ARIB_STD_B67, SDL_Rect{300, 80, 1200, 600}, true, nullptr},
  };

  for (const auto& sc : scenarios) {
    const size_t canvas_elems = static_cast<size_t>(sc.w) * static_cast<size_t>(sc.h) * 4U;
    const size_t tight_elems = hdr_native_upload_staging::fp16_staging_element_count(sc.w, sc.h, sc.roi, true);

    check(hdr_native_upload_staging::fp16_staging_element_count(sc.w, sc.h, sc.roi, false) == canvas_elems, "full canvas element count");
    check(tight_elems == static_cast<size_t>(sc.roi.w) * static_cast<size_t>(sc.roi.h) * 4U, "tight ROI element count");

    test_production_upload_fixture(sc.w, sc.h, sc.trc, sc.roi, sc.difference, sc.texture_rect);
  }

  const SDL_Rect vstack_roi{0, 0, 1920, 1080};
  const SDL_Rect vstack_texture{0, 1080, 1920, 1080};

  test_production_upload_fixture(1920, 1080, AVCOL_TRC_SMPTE2084, vstack_roi, false, &vstack_texture);
}

void test_fresh_tight_right_split_capacity() {
  constexpr int w = 3840;
  constexpr int h = 2160;

  const SDL_Rect right_split{1920, 0, 1920, h};
  const size_t split_tight_elems = hdr_native_upload_staging::fp16_staging_element_count(w, h, right_split, true);
  check(split_tight_elems * sizeof(uint16_t) == 33'177'600U, "fresh full-height 4K right-split tight staging bytes");

  Frame frame(w, h, AVCOL_TRC_SMPTE2084);
  UploadCtxHolder holder;
  hdr_native_fp16_upload::StagingBuffer ref_owner;

  const uint16_t* canvas_ref = build_canvas_reference(w, h, frame, nullptr, holder, ref_owner);
  hdr_native_fp16_upload::StagingBuffer fresh;
  check(fresh.capacity() == 0U, "fresh owner must start with zero capacity");

  const auto produced = production_texture_upload_checked(fresh, w, h, frame.av, right_split, right_split, true, holder.ctx, nullptr, false);
  check(fresh.capacity() == split_tight_elems, "fresh tight right split must allocate only tight staging elements");
  verify_production_upload_view(produced, canvas_ref, w, right_split, right_split, true);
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

void test_buffer_capacity_growth_reuse_and_dimension_clear() {
  constexpr int w = 3840;
  constexpr int h = 2160;

  const SDL_Rect full{0, 0, w, h};
  const SDL_Rect right_split{1920, 0, 1920, h};
  const SDL_Rect small{100, 100, 64, 64};

  UploadCtxHolder holder;
  hdr_native_fp16_upload::StagingBuffer owner;
  Frame frame(w, h, AVCOL_TRC_SMPTE2084);
  hdr_native_fp16_upload::StagingBuffer ref_owner;

  const uint16_t* canvas_ref = build_canvas_reference(w, h, frame, nullptr, holder, ref_owner);

  production_texture_upload_checked(owner, w, h, frame.av, full, full, false, holder.ctx, nullptr, false);

  const size_t grown_cap = owner.capacity();
  const auto tight_reuse = production_texture_upload_checked(owner, w, h, frame.av, right_split, right_split, true, holder.ctx, nullptr, false);

  check(owner.capacity() == grown_cap, "previously grown buffer must not shrink for smaller tight ROI");
  verify_production_upload_view(tight_reuse, canvas_ref, w, right_split, right_split, true);

  production_texture_upload_checked(owner, w, h, frame.av, small, small, false, holder.ctx, nullptr, false);
  check(owner.capacity() == grown_cap, "full canvas capacity must be retained across ROI changes");

  const auto split_default = production_texture_upload_checked(owner, w, h, frame.av, right_split, right_split, false, holder.ctx, nullptr, false);
  verify_production_upload_view(split_default, canvas_ref, w, right_split, right_split, false);

  // Same reset path as Display::set_video_dimensions (hdr_native_fp16_upload::StagingBuffer::reset_dimensions).
  owner.reset_dimensions();

  constexpr int w2 = 1920;
  constexpr int h2 = 1080;

  Frame frame2(w2, h2, AVCOL_TRC_SMPTE2084);
  const SDL_Rect roi2{640, 120, 800, 400};

  const size_t need2_tight = hdr_native_upload_staging::fp16_staging_element_count(w2, h2, roi2, true);
  const size_t need2_full = hdr_native_upload_staging::fp16_staging_element_count(w2, h2, roi2, false);
  hdr_native_fp16_upload::StagingBuffer ref_owner2;

  const uint16_t* canvas_ref2 = build_canvas_reference(w2, h2, frame2, nullptr, holder, ref_owner2);
  check(owner.capacity() == 0U, "reset must drop grown staging before smaller canvas");

  const auto after_reset_tight = production_texture_upload_checked(owner, w2, h2, frame2.av, roi2, roi2, true, holder.ctx, nullptr, false);
  check(owner.capacity() == need2_tight, "first upload after reset must size tight staging without inheriting 4K capacity");
  check(owner.capacity() * sizeof(uint16_t) < grown_cap * sizeof(uint16_t), "dimension change must not inherit oversized capacity");
  verify_production_upload_view(after_reset_tight, canvas_ref2, w2, roi2, roi2, true);

  const auto after_reset_default = production_texture_upload_checked(owner, w2, h2, frame2.av, roi2, roi2, false, holder.ctx, nullptr, false);
  check(owner.capacity() == need2_full, "full-canvas staging must grow after tight upload on the smaller canvas");
  verify_production_upload_view(after_reset_default, canvas_ref2, w2, roi2, roi2, false);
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

    production_texture_upload_checked(owner, w, h, frame.av, roi, roi, false, holder.ctx, nullptr, false);

    const auto t1 = std::chrono::steady_clock::now();
    full_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());

    const auto t2 = std::chrono::steady_clock::now();

    production_texture_upload_checked(owner, w, h, frame.av, roi, roi, true, holder.ctx, nullptr, false);

    const auto t3 = std::chrono::steady_clock::now();
    tight_ms.push_back(std::chrono::duration<double, std::milli>(t3 - t2).count());
  }

  const size_t full_bytes = hdr_native_upload_staging::fp16_staging_element_count(w, h, roi, false) * sizeof(uint16_t);
  const size_t tight_bytes = hdr_native_upload_staging::fp16_staging_element_count(w, h, roi, true) * sizeof(uint16_t);

  std::printf("BENCH synthetic CPU FP16 staging 4K half-roi full_buffer_bytes=%zu tight_bytes=%zu convert_median_full=%.3f ms tight=%.3f ms\n", full_bytes, tight_bytes, median(full_ms), median(tight_ms));
}

}  // namespace

int main() {
  try {
    hdr_color::ensure_pq_rgb48_lut_initialized();
    hdr_color::ensure_hlg_rgb48_lut_initialized();

    test_frame_samples();
    test_fp16_halved_offset_regression_on_fresh_buffer();
    test_split_uploads();
    test_small_canvas_stacked_upload_boundary();

    test_pixel_equivalence();
    test_fresh_tight_right_split_capacity();
    test_production_split_buffer_bytes();
    test_buffer_capacity_growth_reuse_and_dimension_clear();

    bench_if_requested();

    std::puts("test_hdr_native_upload_staging: OK");

    return EXIT_SUCCESS;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return EXIT_FAILURE;
  }
}
