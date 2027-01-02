#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include "frame_metadata.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "scope_manager.h"
#include "video_compare.h"

struct ScopeManagerLifecycleTestAccess {
  static void test_pause_between_display_repaints();
  static void test_channel_selection_on_toggle();

  static SDL_WindowID window_id(const ScopeManager& manager, const ScopeWindow::Type type) { return manager.windows_[ScopeWindow::index(type)]->window_id(); }

  // Let the test queue its first job and drop the caller's gate reference before
  // the real worker can dequeue it. All later submissions use the running worker.
  static void prepare_mailbox(ScopeManager& manager) { manager.native_hdr_slot_ = std::make_unique<ScopeManager::NativeHdrWaveformSlot>(); }

  static void start_worker(ScopeManager& manager) {
    manager.native_hdr_slot_->thread_ = std::thread([&manager] { manager.native_hdr_waveform_worker_main(); });
  }

  static bool has_completed_result(const ScopeManager& manager) {
    std::lock_guard<std::mutex> lock(manager.native_hdr_slot_->mutex_);

    return manager.native_hdr_slot_->completed_ready_;
  }

  static int completed_mask(const ScopeManager& manager) {
    std::lock_guard<std::mutex> lock(manager.native_hdr_slot_->mutex_);

    const auto& slot = *manager.native_hdr_slot_;

    if (!slot.completed_ready_) {
      return -1;
    }

    return (slot.completed_.histogram.ok ? hdr_scope_job::kNativeHdrOutputHistogram : 0) | (slot.completed_.waveform.ok ? hdr_scope_job::kNativeHdrOutputWaveform : 0) |
           (slot.completed_.vectorscope.vectorscope_data ? hdr_scope_job::kNativeHdrOutputVectorscope : 0);
  }
};

namespace {
using namespace hdr_scope_job;
using Type = ScopeWindow::Type;
using Clock = std::chrono::steady_clock;
constexpr auto kTimeout = std::chrono::seconds(10);
constexpr int kFrameSize = 64;
constexpr uint64_t kSamples = kFrameSize * kFrameSize;
constexpr ScopeWindow::Roi kFullRoi{0, 0, kFrameSize, kFrameSize};
constexpr uint8_t kAllOutputs = kNativeHdrOutputWaveform | kNativeHdrOutputHistogram | kNativeHdrOutputVectorscope;

void check(const bool ok, const std::string& message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

struct FrameDeleter {
  void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};

std::unique_ptr<AVFrame, FrameDeleter> make_rgb48(const int64_t pts) {
  std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
  check(frame != nullptr, "allocate frame");

  frame->width = kFrameSize;
  frame->height = kFrameSize;
  frame->format = AV_PIX_FMT_RGB48LE;

  check(av_frame_get_buffer(frame.get(), 0) == 0, "allocate RGB48 buffer");

  std::memset(frame->data[0], 0, static_cast<size_t>(frame->linesize[0]) * kFrameSize);
  frame->pts = pts;
  frame->color_trc = AVCOL_TRC_SMPTE2084;
  frame->color_primaries = AVCOL_PRI_BT2020;
  frame->color_range = AVCOL_RANGE_JPEG;

  FrameMetadata::set_filter_generation(frame.get(), 0);
  FrameMetadata::set_key(frame.get(), FrameMetadata::make_frame_key(frame.get()));

  return frame;
}

struct FramePair {
  explicit FramePair(const int64_t pts) : left(make_rgb48(pts)), right(make_rgb48(pts + 1)) {}

  std::unique_ptr<AVFrame, FrameDeleter> left;
  std::unique_ptr<AVFrame, FrameDeleter> right;
};

ScopesConfig config_for_mask(const uint8_t mask) {
  ScopesConfig config{};
  config.waveform = (mask & kNativeHdrOutputWaveform) != 0;
  config.histogram = (mask & kNativeHdrOutputHistogram) != 0;
  config.vectorscope = (mask & kNativeHdrOutputVectorscope) != 0;

  return config;
}

bool submit(ScopeManager& manager, const ScopesConfig& config, const FramePair& frames, const ScopeWindow::Roi roi = kFullRoi) {
  return manager.submit_native_hdr_waveform_async(
      frames.left.get(),
      frames.right.get(),
      ConversionFit::Stretch,
      kFrameSize,
      kFrameSize,
      kFrameSize,
      kFrameSize,
      roi,
      config.width / 2,
      config.height,
      FrameMetadata::require_key(frames.left.get()),
      FrameMetadata::require_key(frames.right.get()),
      {});
}

void poll_until_applied(ScopeManager& manager, const FramePair& frames, const uint8_t expected_mask) {
  const std::string left_key = FrameMetadata::require_key(frames.left.get());
  const std::string right_key = FrameMetadata::require_key(frames.right.get());

  const auto deadline = Clock::now() + kTimeout;

  do {
    const int mask = ScopeManagerLifecycleTestAccess::completed_mask(manager);

    if (mask >= 0) {
      check(mask == expected_mask, "worker completion must contain exactly the requested outputs");
      check(manager.poll_native_hdr_waveform_ready(left_key, right_key, false, 0), "worker completion must match the paused frame keys");

      manager.render_native_hdr_waveform_if_needed();
      return;
    }

    if (manager.has_fatal_error()) {
      throw std::runtime_error(manager.fatal_error_message());
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while (Clock::now() < deadline);

  throw std::runtime_error("timed out waiting for native HDR scope result");
}

void check_previews(const ScopeManager& manager, const uint8_t mask) {
  check(manager.native_hdr_scope_preview_retained(Type::Waveform) == ((mask & kNativeHdrOutputWaveform) != 0), "unexpected waveform preview state");
  check(manager.native_hdr_scope_preview_retained(Type::Histogram) == ((mask & kNativeHdrOutputHistogram) != 0), "unexpected histogram preview state");
  check(manager.native_hdr_scope_preview_retained(Type::Vectorscope) == ((mask & kNativeHdrOutputVectorscope) != 0), "unexpected vectorscope preview state");
}

void test_all_output_masks() {
  const FramePair frames(1);
  frames.right->color_trc = AVCOL_TRC_ARIB_STD_B67;

  NativeHdrWaveformJob job;
  job.roi_w = job.roi_h = kFrameSize;
  job.left_content_w = job.left_content_h = job.right_content_w = job.right_content_h = kFrameSize;
  job.pane_width = 256;
  job.pane_height = 128;

  check(fill_frame_refs(job, frames.left.get(), frames.right.get()), "fill_frame_refs");

  NativeHdrScopeCompleted completed;

  // Reuse the result so the F2-off cases must also discard any previous grid.
  for (int mask = kAllOutputs; mask >= 0; --mask) {
    job.output_mask = static_cast<uint8_t>(mask);
    compute_native_hdr_scope_job(job, completed);

    const std::string label = "mask " + std::to_string(mask);
    const bool waveform = (mask & kNativeHdrOutputWaveform) != 0;
    const bool histogram = (mask & kNativeHdrOutputHistogram) != 0;
    const bool vectorscope = (mask & kNativeHdrOutputVectorscope) != 0;
    const auto& raster = completed.waveform;

    check(raster.ok == waveform && raster.rgb.empty() == !waveform, label + ": waveform raster");

    if (waveform) {
      check(raster.transfers[0] == AVCOL_TRC_SMPTE2084 && raster.transfers[1] == AVCOL_TRC_ARIB_STD_B67, label + ": waveform pane transfers");
      check(raster.width > 0 && raster.height > 0 && raster.rgb.size() == static_cast<size_t>(raster.width) * raster.height * 3, label + ": waveform dimensions");
    }

    check(completed.histogram.ok == histogram && completed.histogram.histograms.size() == (histogram ? 1U : 0U), label + ": histogram payload");

    if (histogram) {
      const auto& data = completed.histogram.histograms.front();
      check(data.left.valid_total == kSamples && data.right.valid_total == kSamples, label + ": histogram counts");
    }

    const auto& vectorscope_data = completed.vectorscope.vectorscope_data;
    check(completed.vectorscope.ok == vectorscope && (vectorscope_data != nullptr) == vectorscope, label + ": vectorscope grid must exist only when requested");

    if (vectorscope) {
      const auto neutral = hdr_vectorscope::cb_cr_bins_to_flat_index(hdr_vectorscope::kNeutralBin, hdr_vectorscope::kNeutralBin);
      check(
          vectorscope_data->left.valid_total == kSamples && vectorscope_data->right.valid_total == kSamples && vectorscope_data->left.bins[neutral] == kSamples && vectorscope_data->right.bins[neutral] == kSamples,
          label + ": vectorscope counts");
    }
  }
}

void test_scope_titles() {
  const auto config = config_for_mask(kAllOutputs);

  for (const bool hdr : {false, true}) {
    ScopeManager manager(config, hdr, 0, hdr);

    const auto check_titles = [&](const std::string& region) {
      const auto expect = [&](const Type type, const std::string& name) {
        auto* window = SDL_GetWindowFromID(ScopeManagerLifecycleTestAccess::window_id(manager, type));
        check(window != nullptr, "find scope window");

        const std::string expected = name + (hdr ? " (HDR)" : "") + region;
        const std::string actual = SDL_GetWindowTitle(window);
        check(actual == expected, "expected '" + expected + "', got '" + actual + "'");
      };

      expect(Type::Histogram, "Histogram");
      expect(Type::Vectorscope, "Vectorscope");
      expect(Type::Waveform, "Waveform");
    };

    check_titles("");

    manager.set_roi(kFullRoi, kFrameSize, kFrameSize);
    check_titles("");

    constexpr ScopeWindow::Roi zoomed{7, 11, 32, 24};
    manager.set_roi(zoomed, kFrameSize, kFrameSize);
    check_titles("   (7,11)-(38,34)");

    if (hdr) {
      const FramePair frames(10);
      frames.right->color_trc = AVCOL_TRC_ARIB_STD_B67;
      check(submit(manager, config, frames, zoomed), "submit zoomed HDR scope job");

      manager.render_native_hdr_waveform_if_needed();
      check_titles("   (7,11)-(38,34)");

      poll_until_applied(manager, frames, kAllOutputs);
      check_titles("   (7,11)-(38,34)");
    }

    manager.set_roi({15, 20, 32, 24}, kFrameSize, kFrameSize);
    check_titles("   (15,20)-(46,43)");

    manager.set_roi({63, 63, 32, 24}, kFrameSize, kFrameSize);
    check_titles("   (63,63)-(63,63)");

    manager.set_roi({}, kFrameSize, kFrameSize);
    check_titles("");

    manager.set_roi({0, 0, 32, 24}, kFrameSize, kFrameSize);
    check_titles("   (0,0)-(31,23)");

    manager.set_roi({0, 0, 32, 24}, 32, 24);
    check_titles("");
  }
}

void test_hdr_window_sizes() {
  const auto size = [](ScopeManager& manager, Type type, int expected_width, int expected_height) {
    auto* window = SDL_GetWindowFromID(ScopeManagerLifecycleTestAccess::window_id(manager, type));
    int width = 0, height = 0;

    check(window && SDL_GetWindowSize(window, &width, &height), "read initial scope window size");
    check(width == expected_width && height == expected_height, "wrong initial HDR scope size");
  };

  auto config = config_for_mask(kAllOutputs);

  {
    ScopeManager manager(config, true, 0, true);
    size(manager, Type::Histogram, 1024, 256);
    size(manager, Type::Waveform, 1024, 256);
    size(manager, Type::Vectorscope, 800, 432);
  }

  config.size_explicit = true;
  config.width = 640;
  config.height = 384;

  ScopeManager custom(config, true, 0, true);

  for (const auto type : ScopeWindow::all_types()) {
    size(custom, type, config.width, config.height);
  }
}

void test_no_worker_until_valid_submit() {
  const FramePair frames(10);
  const auto disabled = config_for_mask(0);

  ScopeManager no_scopes(disabled, true, 0, true);
  check(!submit(no_scopes, disabled, frames), "no scopes must reject a valid submit");
  check(!no_scopes.native_hdr_waveform_worker_running(), "no scopes must not start the worker");

  const auto config = config_for_mask(kNativeHdrOutputVectorscope);
  ScopeManager manager(config, true, 0, true);

  check(!manager.native_hdr_waveform_worker_running(), "F2 must not start the worker at construction");
  check(!submit(manager, config, frames, {0, 0, 0, 0}), "invalid ROI submit should fail");
  check(!manager.native_hdr_waveform_worker_running(), "invalid ROI must not start the worker");
  check(submit(manager, config, frames), "valid F2 submit should succeed");
  check(manager.native_hdr_waveform_worker_running(), "first valid F2 submit must start the worker");

  poll_until_applied(manager, frames, kNativeHdrOutputVectorscope);
  check_previews(manager, kNativeHdrOutputVectorscope);
}

void test_close_scope_keeps_survivors(const Type closed, const uint8_t closed_output, const bool close_event) {
  const FramePair frames(20);
  const auto config = config_for_mask(kAllOutputs);
  const uint8_t survivors = kAllOutputs & ~closed_output;

  ScopeManager manager(config, true, 0, true);
  check(submit(manager, config, frames), "submit all scopes before closing one");

  poll_until_applied(manager, frames, kAllOutputs);
  check_previews(manager, kAllOutputs);
  check(!manager.native_hdr_scope_resubmit_due_pending(), "applying the initial result must not request a resubmit");

  const auto id = ScopeManagerLifecycleTestAccess::window_id(manager, closed);

  if (close_event) {
    SDL_Event event{};
    event.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    event.window.windowID = id;

    check(manager.handle_event(event), "scope window must consume its close event");
    check(SDL_GetWindowFromID(id) != nullptr, "window close must be deferred until reconcile");

    manager.reconcile();
  } else {
    check(!manager.request_toggle(closed), "toggle must close the scope");
  }

  check(SDL_GetWindowFromID(id) == nullptr, "closed scope window must be destroyed");
  check(manager.native_hdr_scope_resubmit_due_pending(), "closing one scope must request a paused resubmit for survivors");
  check_previews(manager, survivors);

  manager.clear_native_hdr_scope_resubmit_due();
  check(submit(manager, config, frames), "resubmit the same paused frames for the survivors");

  poll_until_applied(manager, frames, survivors);
  check_previews(manager, survivors);
}

// The job owns the last reference. FFmpeg invokes the callback when the worker
// releases its frames, after computation but before the mailbox publish check.
class BeforePublishGate {
 public:
  void attach(AVFrame& frame) {
    frame.opaque_ref = av_buffer_create(&token_, sizeof(token_), &BeforePublishGate::on_release, this, 0);
    check(frame.opaque_ref != nullptr, "allocate job gate");
  }

  void wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    check(cv_.wait_for(lock, kTimeout, [this] { return reached_; }), "timed out waiting for in-flight job to reach publish gate");
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex_);

    released_ = true;
    cv_.notify_all();
  }

 private:
  static void on_release(void* opaque, uint8_t*) {
    auto& gate = *static_cast<BeforePublishGate*>(opaque);

    std::unique_lock<std::mutex> lock(gate.mutex_);

    gate.reached_ = true;
    gate.cv_.notify_all();
    gate.cv_.wait(lock, [&gate] { return gate.released_; });
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  uint8_t token_{0};
  bool reached_{false};
  bool released_{false};
};

void test_invalidation_discards_pending_and_in_flight_f2(const bool reopen) {
  BeforePublishGate old_gate;
  BeforePublishGate fresh_gate;

  const auto config = config_for_mask(kNativeHdrOutputVectorscope);
  ScopeManager manager(config, true, 0, true);
  const FramePair old_frames(30);
  const FramePair pending_frames(40);
  const FramePair replacement_frames(50);

  FramePair fresh_frames(60);

  struct ReleaseGates {
    BeforePublishGate& old_gate;
    BeforePublishGate& fresh_gate;

    ~ReleaseGates() {
      old_gate.release();
      fresh_gate.release();
    }
  } release_on_failure{old_gate, fresh_gate};

  auto submit_gated = [&](const FramePair& frames, BeforePublishGate& gate, const ScopeWindow::Roi roi) {
    gate.attach(*frames.left);
    check(submit(manager, config, frames, roi), "submit gated F2 job");
    check(av_buffer_get_ref_count(frames.left->opaque_ref) == 2, "worker job must own a gate reference");

    av_buffer_unref(&frames.left->opaque_ref);
  };

  ScopeManagerLifecycleTestAccess::prepare_mailbox(manager);
  submit_gated(old_frames, old_gate, kFullRoi);
  ScopeManagerLifecycleTestAccess::start_worker(manager);
  old_gate.wait();

  check(submit(manager, config, pending_frames), "queue second F2 job behind in-flight job");
  check(av_buffer_get_ref_count(pending_frames.left->buf[0]) == 2, "pending job must retain the frame");
  check(submit(manager, config, replacement_frames), "replace the pending F2 job");
  check(av_buffer_get_ref_count(pending_frames.left->buf[0]) == 1, "replacing pending work must release its frame");
  check(av_buffer_get_ref_count(replacement_frames.left->buf[0]) == 2, "replacement job must retain the frame");

  if (reopen) {
    check(!manager.request_toggle(Type::Vectorscope), "close in-flight F2");
    check(manager.request_toggle(Type::Vectorscope), "reopen F2 with a fresh epoch");
  } else {
    // The display uses this same epoch bump for seek, swap and ROI changes.
    manager.bump_native_hdr_waveform_epoch();
  }

  check(av_buffer_get_ref_count(replacement_frames.left->buf[0]) == 1, "epoch bump must immediately release pending frames");

  fresh_frames.left.swap(fresh_frames.right);
  submit_gated(fresh_frames, fresh_gate, {3, 5, 37, 29});
  old_gate.release();
  fresh_gate.wait();

  check(!ScopeManagerLifecycleTestAccess::has_completed_result(manager), "old in-flight F2 must not publish after epoch bump");
  check_previews(manager, 0);

  fresh_gate.release();
  poll_until_applied(manager, fresh_frames, kNativeHdrOutputVectorscope);
  check_previews(manager, kNativeHdrOutputVectorscope);
}
}  // namespace

void ScopeManagerLifecycleTestAccess::test_channel_selection_on_toggle() {
  const FramePair frames(80);
  auto config = config_for_mask(0);
  check(config.hdr.color_modes.histogram == ScopeColorMode::Luminance && config.hdr.color_modes.waveform == ScopeColorMode::Luminance && config.hdr.color_modes.vectorscope == ScopeColorMode::Yuv, "default HDR configuration");

  config.hdr.color_modes = parse_scope_color_modes("yuv:rgb:rgb", true);
  config.hdr.histogram = hdr_scope::parse_histogram("components=cb:display_mode=parade", config.hdr.color_modes.histogram);
  config.hdr.waveform = hdr_scope::parse_waveform("display=stack", config.hdr.color_modes.waveform);

  ScopeManager manager(config, true, 0, true);

  for (auto type : ScopeWindow::all_types()) {
    check(manager.request_toggle(type), "open channel plots by toggle");
  }

  manager.set_roi(kFullRoi, kFrameSize, kFrameSize);
  check(submit(manager, config, frames), "submit channel jobs");

  const auto deadline = Clock::now() + kTimeout;

  while (!has_completed_result(manager) && Clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  check(has_completed_result(manager), "channel job completed");

  {
    std::lock_guard<std::mutex> lock(manager.native_hdr_slot_->mutex_);

    const auto& result = manager.native_hdr_slot_->completed_;
    check(result.histogram.channels.mode == ScopeColorMode::Yuv && result.histogram.histograms.size() == 1 && result.histogram.histograms.front().left.bins[128] == kSamples, "F1 selected Cb");
    check(result.vectorscope.vectorscope_data && result.vectorscope.vectorscope_data->rgb_axes, "F2 selected B/R");
    check(result.waveform.channels.mode == ScopeColorMode::Rgb && result.waveform.channels.count() == 3, "F3 selected RGB");
    check(result.waveform.stats[0].peak_rows.size() == 3U * (config.width / 2), "stacked F3 preserves the whole pane width after toggle");
  }

  poll_until_applied(manager, frames, kAllOutputs);
  check_previews(manager, kAllOutputs);
}

void ScopeManagerLifecycleTestAccess::test_pause_between_display_repaints() {
  const FramePair frames(70);
  VideoCompareConfig config{};
  config.native_hdr = true;
  config.use_10_bpc = true;
  config.scopes = config_for_mask(kAllOutputs);

  ScopeManager manager(config.scopes, config.use_10_bpc, 0, config.native_hdr);
  manager.set_roi(kFullRoi, kFrameSize, kFrameSize);

  VideoCompare::ScopeUpdateState update;
  VideoCompare::NativeHdrScopePlaybackState playback;

  const auto service = [&](const bool playing, const bool repaint) {
    VideoCompare::service_native_hdr_scope_for_playback(manager, config, update, playback, frames.left.get(), frames.right.get(), kFullRoi, playing, false, false, 0, repaint, {});
  };

  const auto submit_count = [&] { return manager.native_hdr_submit_seq_.load(std::memory_order_relaxed); };

  const auto await_preview = [&](const bool playing) {
    const auto deadline = Clock::now() + kTimeout;

    while (manager.native_hdr_last_applied_seq_ != submit_count() && Clock::now() < deadline) {
      service(playing, false);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    check(manager.native_hdr_last_applied_seq_ == submit_count(), "timed out waiting for replacement plots");
    check_previews(manager, kAllOutputs);
  };

  service(true, true);
  check(submit_count() == 1, "playing repaint submits all scopes");

  await_preview(true);

  service(false, false);
  check(submit_count() == 1, "poll-only pause must not submit");
  check_previews(manager, kAllOutputs);

  service(false, true);
  check(submit_count() == 2, "next paused repaint must submit even with the same sample");

  await_preview(false);

  service(false, false);
  service(false, true);

  check(submit_count() == 2, "unchanged paused calls must not resubmit");
  check_previews(manager, kAllOutputs);

  // A changed selection invalidates work immediately. The next result can
  // arrive several repaints later, including after a window exposure.
  manager.set_roi({3, 5, 37, 29}, kFrameSize, kFrameSize);
  manager.bump_native_hdr_waveform_epoch();

  for (const auto& window : manager.windows_) {
    check(!window->native_hdr_should_present(), "changing selection must not schedule an empty frame");

    window->render();
  }

  check_previews(manager, kAllOutputs);
}

int main() {
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
  SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");

  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::cerr << "SDL_Init failed: " << SDL_GetError() << "\n";
    return EXIT_FAILURE;
  }

  if (!TTF_Init()) {
    std::cerr << "TTF_Init failed: " << SDL_GetError() << "\n";
    SDL_Quit();
    return EXIT_FAILURE;
  }

  try {
    test_all_output_masks();
    test_scope_titles();
    test_hdr_window_sizes();
    test_no_worker_until_valid_submit();

    test_close_scope_keeps_survivors(Type::Vectorscope, kNativeHdrOutputVectorscope, false);
    test_close_scope_keeps_survivors(Type::Vectorscope, kNativeHdrOutputVectorscope, true);
    test_close_scope_keeps_survivors(Type::Histogram, kNativeHdrOutputHistogram, false);

    test_invalidation_discards_pending_and_in_flight_f2(false);
    test_invalidation_discards_pending_and_in_flight_f2(true);

    ScopeManagerLifecycleTestAccess::test_pause_between_display_repaints();
    ScopeManagerLifecycleTestAccess::test_channel_selection_on_toggle();

    std::cout << "OK test_hdr_scope_manager_lifecycle\n";
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";

    TTF_Quit();
    SDL_Quit();

    return EXIT_FAILURE;
  }

  TTF_Quit();
  SDL_Quit();

  return EXIT_SUCCESS;
}
