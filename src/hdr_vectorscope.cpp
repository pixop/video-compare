#include "hdr_vectorscope.h"
#include "hdr_vectorscope_projection.h"
#include "hdr_color.h"
#include "hdr_luminance_scope_row.h"
#include "hdr_metadata.h"
#include "row_workers.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>

namespace hdr_vectorscope {

namespace {

using namespace hdr_luminance_waveform;
using SampleBounds = hdr_luminance_scope_row::SampleBounds;

constexpr int kMaxVectorscopeRowWorkers = 4;
constexpr int kMinVectorscopeRowsForParallel = 128;
constexpr int kMinVectorscopePixelsForParallel = 512 * 512;
constexpr int kProjectionBatchSize = 128;

std::array<Bt2111BarTarget, 6> build_bt2111_bar_targets(const int high_code, const int black_code, const int code_span) {
  struct Bar {
    const char* name;
    bool r, g, b;
  };
  static constexpr std::array<Bar, 6> kBars{{
      {"R", true, false, false},
      {"G", false, true, false},
      {"B", false, false, true},
      {"C", false, true, true},
      {"M", true, false, true},
      {"Y", true, true, false},
  }};
  const float high = static_cast<float>(high_code - black_code) / code_span;
  const auto high_rgb48 = static_cast<uint16_t>(std::lround(high * 65535.0F));
  std::array<Bt2111BarTarget, 6> out{};
  for (size_t i = 0; i < kBars.size(); ++i) {
    const Bar& bar = kBars[i];
    Bt2111BarTarget& target = out[i];
    target.name = bar.name;
    target.r = bar.r ? high_rgb48 : 0;
    target.g = bar.g ? high_rgb48 : 0;
    target.b = bar.b ? high_rgb48 : 0;
    bt2020_rgb_unit_to_cb_cr(bar.r ? high : 0.0F, bar.g ? high : 0.0F, bar.b ? high : 0.0F, target.cb, target.cr);
  }
  return out;
}

enum class PaneAccumMode {
  NativeDirect,
  SdrDerivedPq,
};

PaneAccumMode pane_accum_mode(const PaneVectorscope& pane) {
  if (pane.status != PaneStatus::Ok) {
    return PaneAccumMode::NativeDirect;
  }
  if (pane.plot_transfer == PanePlotTransfer::SdrDerivedPq) {
    return PaneAccumMode::SdrDerivedPq;
  }
  return PaneAccumMode::NativeDirect;
}

inline void project_rgb48_native(const uint16_t r, const uint16_t g, const uint16_t b, int& index_out) {
  index_out = projection::rgb48_native_flat_index(r, g, b);
}

// Match the SDR planar RGB vectorscope. B′ increases rightward and R′ upward.
inline int blue_red_index(uint16_t r, uint16_t b) {
  const auto bin = [](int code) { return (code * (kGridSize - 1) + 32767) / 65535; };
  return bin(b) + kGridSize * bin(r);
}

inline int exact_sdr_grid_index(const std::array<float, 3>& nits, bool rgb_axes) {
  const auto pq = hdr_color::linear_bt2020_nits_to_pq_rgb48(nits);
  return rgb_axes ? blue_red_index(pq[0], pq[2]) : projection::rgb48_native_flat_index(pq[0], pq[1], pq[2]);
}

void increment_bins_scalar(PaneVectorscope& out, const int index) {
  ++out.bins[static_cast<size_t>(index)];
  ++out.valid_total;
}

void clear_counts(PaneVectorscope& pane) {
  std::fill(pane.bins.begin(), pane.bins.end(), 0);
  pane.valid_total = 0;
}

void accumulate_bounds_scalar(const AVFrame& frame, const ConversionFit fit, const int content_w, const int content_h, const float sdr_white_nits, const SampleBounds& bounds, PaneVectorscope& out) {
  if (!bounds.valid || frame.data[0] == nullptr || out.status != PaneStatus::Ok) {
    return;
  }
  const PaneAccumMode mode = pane_accum_mode(out);
  for (int sy = bounds.y0; sy < bounds.y1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(frame.data[0] + static_cast<ptrdiff_t>(sy) * frame.linesize[0]);
    for (int x = bounds.x0; x < bounds.x1; ++x) {
      if (!is_sampleable_canvas_pixel(fit, frame.width, frame.height, content_w, content_h, x, sy)) {
        continue;
      }
      const uint16_t* pixel = row + x * 3;
      int index = 0;
      if (mode == PaneAccumMode::SdrDerivedPq) {
        const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(pixel[0], pixel[1], pixel[2], frame.color_trc, {sdr_white_nits}, frame.color_primaries);
        index = exact_sdr_grid_index(nits, false);
      } else {
        project_rgb48_native(pixel[0], pixel[1], pixel[2], index);
      }
      increment_bins_scalar(out, index);
    }
  }
}

// Predict the grid cell without evaluating six powers per SDR pixel. Round
// positive binary32 nits to the nearest 11-bit mantissa, keeping the spacing
// relative even near black. Build once, only when an SDR pane is requested.
struct PqGridLookup {
  static_assert(sizeof(float) == sizeof(uint32_t) && std::numeric_limits<float>::is_iec559, "Expected IEEE binary32");
  static constexpr int kFractionBits = 11;
  static constexpr int kShift = 23 - kFractionBits;
  static constexpr uint32_t kFirst = (127 - 30) << kFractionBits;
  static constexpr uint32_t kLast = (127 + 14) << kFractionBits;
  std::array<float, kLast - kFirst + 1> grid;

  PqGridLookup() {
    for (uint32_t key = kFirst; key <= kLast; ++key) {
      const uint32_t bits = key << kShift;
      float nits;
      std::memcpy(&nits, &bits, sizeof(nits));
      grid[key - kFirst] = (kGridSize - 1) * hdr_color::linear_nits_to_pq_signal(nits);
    }
  }

  float operator()(float nits) const {
    nits = std::max(1.0F / (1U << 30), std::min(nits, hdr_color::kPqSignalMaxNits));
    uint32_t bits;
    std::memcpy(&bits, &nits, sizeof(bits));
    const uint32_t key = (bits + (1U << (kShift - 1))) >> kShift;
    return grid[key - kFirst];
  }
};

struct RowAccumContext {
  const uint8_t* base{nullptr};
  int linesize{0};
  int bounds_x0{0};
  int bounds_x1{0};
  bool rgb_axes{false};
  AVColorTransferCharacteristic trc{AVCOL_TRC_UNSPECIFIED};
  AVColorPrimaries primaries{AVCOL_PRI_UNSPECIFIED};
  float sdr_white_nits{hdr_color::kDefaultSdrWhiteNits};
  const PqGridLookup* pq_grid{nullptr};
};

inline int sdr_grid_index(const RowAccumContext& ctx, const uint16_t* pixel) {
  const auto nits = hdr_color::hdr_rgb48_pixel_to_display_linear_nits(pixel[0], pixel[1], pixel[2], ctx.trc, {ctx.sdr_white_nits}, ctx.primaries);
  const auto& pq = *ctx.pq_grid;
  const float r = pq(nits[0]);
  const float b = pq(nits[2]);
  float x = b, y = r;
  if (!ctx.rgb_axes) {
    // The chroma transform is linear, so apply it directly in grid units.
    bt2020_rgb_unit_to_cb_cr(r, pq(nits[1]), b, x, y);
    x += kNeutralBin;
    y += kNeutralBin;
  }
  const int ix = static_cast<int>(x + 0.5F);
  const int iy = static_cast<int>(y + 0.5F);
  // The maximum PQ slope versus ln(nits) is < 0.11, so rounding the
  // mantissa costs < 256 * 0.11 / 4096 = 0.007 bins. Neither chroma axis
  // amplifies this bound. Allow extra room for float and RGB48 rounding.
  constexpr float kGuard = 1.0F / 32;
  if (std::abs(x - ix) >= 0.5F - kGuard || std::abs(y - iy) >= 0.5F - kGuard) {
    return exact_sdr_grid_index(nits, ctx.rgb_axes);
  }
  return ix + iy * kGridSize;
}

void accumulate_row_range(const RowAccumContext& ctx, const int sy0, const int sy1, PaneVectorscope& out) {
  // sample_bounds_for_horizon already excludes canvas padding.
  for (int sy = sy0; sy < sy1; ++sy) {
    const uint16_t* row = reinterpret_cast<const uint16_t*>(ctx.base + static_cast<ptrdiff_t>(sy) * ctx.linesize);
    if (ctx.pq_grid) {
      for (int x = ctx.bounds_x0; x < ctx.bounds_x1; ++x) {
        ++out.bins[sdr_grid_index(ctx, row + x * 3)];
      }
    } else if (ctx.rgb_axes) {
      for (int x = ctx.bounds_x0; x < ctx.bounds_x1; ++x) {
        ++out.bins[blue_red_index(row[3 * x], row[3 * x + 2])];
      }
    } else {
      alignas(32) int indices[kProjectionBatchSize];
      for (int x = ctx.bounds_x0; x < ctx.bounds_x1; x += kProjectionBatchSize) {
        const int batch = std::min(kProjectionBatchSize, ctx.bounds_x1 - x);
        projection::rgb48_native_indices_batch(row + x * 3, batch, indices);
        for (int i = 0; i < batch; ++i) {
          ++out.bins[static_cast<size_t>(indices[i])];
        }
      }
    }
  }
  out.valid_total += static_cast<uint64_t>(sy1 - sy0) * (ctx.bounds_x1 - ctx.bounds_x0);
}

void merge_pane_vectorscope(PaneVectorscope& into, const PaneVectorscope& part) {
  for (size_t i = 0; i < into.bins.size(); ++i) {
    into.bins[i] += part.bins[i];
  }
  into.valid_total += part.valid_total;
}

int effective_vectorscope_row_workers(const int sample_rows, const int sample_width, const int force_row_workers) {
  if (force_row_workers == 1 || sample_rows <= 0 || sample_width <= 0) {
    return 1;
  }
  if (force_row_workers >= 2) {
    return std::min(force_row_workers, kMaxVectorscopeRowWorkers);
  }
  const unsigned int hc = std::thread::hardware_concurrency();
  if (hc == 0U) {
    return 1;
  }
  int budget = std::min(kMaxVectorscopeRowWorkers, static_cast<int>(hc / 2));
  if (budget < 2) {
    return 1;
  }
  if (sample_rows < kMinVectorscopeRowsForParallel) {
    return 1;
  }
  const long long pixels = static_cast<long long>(sample_rows) * static_cast<long long>(sample_width);
  if (pixels < kMinVectorscopePixelsForParallel) {
    return 1;
  }
  budget = std::min(budget, sample_rows);
  return std::max(1, budget);
}

struct VectorscopeWorkerSlot {
  std::unique_ptr<RowWorkers> pool;
  int pool_size{0};
};

VectorscopeWorkerSlot& vectorscope_worker_slot() {
  thread_local VectorscopeWorkerSlot slot;
  return slot;
}

RowWorkers& vectorscope_row_workers(const int worker_count) {
  VectorscopeWorkerSlot& slot = vectorscope_worker_slot();
  if (!slot.pool || slot.pool_size != worker_count) {
    slot.pool = std::make_unique<RowWorkers>(worker_count);
    slot.pool_size = worker_count;
  }
  return *slot.pool;
}

std::array<uint8_t, 4>& vectorscope_dispatch_slots() {
  thread_local std::array<uint8_t, 4> slots{};
  return slots;
}

std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& vectorscope_worker_partials() {
  thread_local std::array<PaneVectorscope, kMaxVectorscopeRowWorkers> partials{};
  return partials;
}

}  // namespace

void bt2020_rgb_unit_to_cb_cr(const float r_unit, const float g_unit, const float b_unit, float& cb_out, float& cr_out) {
  const float y = hdr_color::kBt2020LumaCoeffR * r_unit + hdr_color::kBt2020LumaCoeffG * g_unit + hdr_color::kBt2020LumaCoeffB * b_unit;
  cb_out = (b_unit - y) / kCbScale;
  cr_out = (r_unit - y) / kCrScale;
}

int quantize_cb_cr_axis_to_bin(const float axis_value) {
  const double clamped = std::max<double>(kAxisMin, std::min<double>(kAxisMax, axis_value));
  return static_cast<int>((clamped - kAxisMin) * (kGridSize - 1) + 0.5);
}

int cb_cr_bins_to_flat_index(const int cb_bin, const int cr_bin) { return cb_bin + cr_bin * kGridSize; }

int flat_index_from_rgb48(const uint16_t r, const uint16_t g, const uint16_t b) {
  return projection::rgb48_native_flat_index(r, g, b);
}

const std::array<Bt2111BarTarget, 6>& bt2111_chromatic_bar_targets_pq() {
  // ITU-R BT.2111-2 (2020), main PQ 58% bars: full-range 10-bit R′G′B′.
  static const std::array<Bt2111BarTarget, 6> targets = build_bt2111_bar_targets(593, 0, 1023);
  return targets;
}

const std::array<Bt2111BarTarget, 6>& bt2111_chromatic_bar_targets_hlg() {
  // ITU-R BT.2111-2 (2020), main HLG 75% bars: narrow-range 10-bit R′G′B′.
  // The pane projects full-range RGB48, so expand 64–940 to 0–1 first.
  static const std::array<Bt2111BarTarget, 6> targets = build_bt2111_bar_targets(721, 64, 876);
  return targets;
}

uint64_t shared_density_scale_max(const VectorscopeData& data) {
  uint64_t peak = 0;
  for (const PaneVectorscope* pane : {&data.left, &data.right}) {
    if (pane->status != PaneStatus::Ok || pane->valid_total == 0) {
      continue;
    }
    for (uint64_t c : pane->bins) {
      peak = std::max(peak, c);
    }
  }
  return peak;
}

void qualify_pane(const AVFrame& frame, PaneVectorscope& pane_out) {
  clear_counts(pane_out);
  pane_out.plot_transfer = PanePlotTransfer::NativePq;
  try {
    // The converter preserves the effective source tags on full-range RGB48.
    // Do not infer a gamut here: in particular, an untagged BT.601 matrix is ambiguous.
    hdr_metadata::validate_hdr_converted_frame("vectorscope", frame);
    hdr_metadata::validate_effective_native_hdr_tags(
        "vectorscope", {frame.color_primaries, frame.color_trc, frame.colorspace, frame.color_range, static_cast<AVPixelFormat>(frame.format)});
  } catch (const std::runtime_error&) {
    pane_out.status = PaneStatus::Unavailable;
    return;
  }
  pane_out.status = PaneStatus::Ok;
  if (frame.color_trc == AVCOL_TRC_SMPTE2084) {
    pane_out.plot_transfer = PanePlotTransfer::NativePq;
  } else if (frame.color_trc == AVCOL_TRC_ARIB_STD_B67) {
    pane_out.plot_transfer = PanePlotTransfer::NativeHlg;
  } else {
    pane_out.plot_transfer = PanePlotTransfer::SdrDerivedPq;
  }
}

void accumulate_bounds_row_scan(const AVFrame& frame, const float sdr_white_nits, const SampleBounds& bounds, PaneVectorscope& out, const int force_row_workers, bool rgb_axes = false) {
  std::array<uint8_t, 4>& submitter_slots = vectorscope_dispatch_slots();
  submitter_slots.fill(0);
  if (!bounds.valid || frame.data[0] == nullptr || out.status != PaneStatus::Ok) {
    return;
  }
  RowAccumContext ctx;
  ctx.base = frame.data[0];
  ctx.linesize = frame.linesize[0];
  ctx.bounds_x0 = bounds.x0;
  ctx.bounds_x1 = bounds.x1;
  ctx.rgb_axes = rgb_axes;
  ctx.trc = frame.color_trc;
  ctx.primaries = frame.color_primaries;
  ctx.sdr_white_nits = sdr_white_nits;
  if (pane_accum_mode(out) == PaneAccumMode::SdrDerivedPq) {
    static const PqGridLookup pq_grid;
    ctx.pq_grid = &pq_grid;
  }

  const int row_count = bounds.y1 - bounds.y0;
  const int sample_width = bounds.x1 - bounds.x0;
  const int worker_count = effective_vectorscope_row_workers(row_count, sample_width, force_row_workers);
  if (worker_count <= 1) {
    accumulate_row_range(ctx, bounds.y0, bounds.y1, out);
    return;
  }
  RowWorkers& workers = vectorscope_row_workers(worker_count);
  std::array<PaneVectorscope, kMaxVectorscopeRowWorkers>& partials = vectorscope_worker_partials();
  const int active_workers = std::min(worker_count, row_count);
  for (int i = 0; i < active_workers; ++i) {
    clear_counts(partials[static_cast<size_t>(i)]);
  }
  workers.run_static_indexed(row_count, [&](const int start_row, const int end_row, const int worker_idx) {
    submitter_slots[static_cast<size_t>(worker_idx)] = 1;
    PaneVectorscope& local = partials[static_cast<size_t>(worker_idx)];
    const int sy0 = bounds.y0 + start_row;
    const int sy1 = bounds.y0 + end_row;
    accumulate_row_range(ctx, sy0, sy1, local);
  });
  for (int i = 0; i < active_workers; ++i) {
    merge_pane_vectorscope(out, partials[static_cast<size_t>(i)]);
  }
}

void accumulate_pane_vectorscope_scalar_baseline(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, PaneVectorscope& out,
                                                   const float sdr_white_nits) {
  qualify_pane(frame, out);
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds_scalar(frame, fit, content_w, content_h, sdr_white_nits, bounds, out);
}

void accumulate_pane_vectorscope_with_row_workers(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, PaneVectorscope& out,
                                                  const int force_row_workers, const float sdr_white_nits) {
  qualify_pane(frame, out);
  const SampleBounds bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
  accumulate_bounds_row_scan(frame, sdr_white_nits, bounds, out, force_row_workers);
}

void accumulate_pane_vectorscope_optimized(const AVFrame& frame, const WaveformHorizon& horizon, const ConversionFit fit, const int content_w, const int content_h, PaneVectorscope& out,
                                           const float sdr_white_nits) {
  accumulate_pane_vectorscope_with_row_workers(frame, horizon, fit, content_w, content_h, out, 0, sdr_white_nits);
}

const std::array<uint8_t, 4>& last_vectorscope_dispatch_slots() { return vectorscope_dispatch_slots(); }

void release_vectorscope_row_workers() {
  VectorscopeWorkerSlot& slot = vectorscope_worker_slot();
  slot.pool.reset();
  slot.pool_size = 0;
}

void compute_vectorscope_data(const AVFrame& left, const AVFrame& right, const ConversionFit fit, const int left_content_w, const int left_content_h, const int right_content_w, const int right_content_h,
                              const int roi_x, const int roi_y, const int roi_w, const int roi_h, VectorscopeData& out, const hdr_color::ReferencePair levels, ScopeColorMode mode) {
  out.rgb_axes = mode == ScopeColorMode::Rgb;
  const auto scan = [&](const AVFrame& frame, int content_w, int content_h, PaneVectorscope& pane, float sdr_white_nits) {
    qualify_pane(frame, pane);
    const auto horizon = shared_waveform_horizon(frame.width, frame.height, roi_x, roi_y, roi_w, roi_h);
    const auto bounds = hdr_luminance_scope_row::sample_bounds_for_horizon(horizon, fit, frame.width, frame.height, content_w, content_h);
    accumulate_bounds_row_scan(frame, sdr_white_nits, bounds, pane, 0, out.rgb_axes);
  };
  scan(left, left_content_w, left_content_h, out.left, levels.left.sdr_white_nits);
  scan(right, right_content_w, right_content_h, out.right, levels.right.sdr_white_nits);
}

}  // namespace hdr_vectorscope