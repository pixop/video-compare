#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "config.h"
#include "conversion_geometry.h"
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "scope_window.h"
extern "C" {
#include <libavutil/frame.h>
}

class ScopeManager {
 public:
  ScopeManager(const ScopesConfig& config, bool use_10_bpc, int display_number, bool native_hdr = false);
  ~ScopeManager();

  // Dispatch a single SDL event to scope windows; returns true if consumed.
  // Windows that request close are destroyed later by reconcile() at a safe sync point.
  bool handle_event(const SDL_Event& event);

  // Request toggle; returns true if a window was opened (so caller can refocus main window)
  bool request_toggle(ScopeWindow::Type type);

  // Update ROI for all open scope windows
  void set_roi(const ScopeWindow::Roi& roi);
  void bump_native_hdr_waveform_epoch();
  void clear_native_hdr_waveform_preview();
  bool submit_native_hdr_waveform_async(const AVFrame* left, const AVFrame* right, ConversionFit fit, int left_content_w, int left_content_h, int right_content_w, int right_content_h,
                                        const ScopeWindow::Roi& roi, int pane_width, int pane_height, const std::string& left_key, const std::string& right_key, float sdr_white_nits);
  bool poll_native_hdr_waveform_ready(const std::string& expected_left_key, const std::string& expected_right_key, bool playing, int64_t now_us);
  void render_native_hdr_waveform_if_needed();

  // Start/stop workers to match windows and destroy windows that requested close
  void reconcile();

  // Submit current pair of frames to all active scope workers
  void submit_jobs(const AVFrame* left_frame, const AVFrame* right_frame);
  // Wait for all submitted jobs to complete
  void wait_all();
  // Render all open scope windows (main thread)
  void render_all();
  // Returns true if any scope window requested a refresh (e.g., resize)
  bool consume_refresh_request();

  // Returns true if any scope window is open
  bool has_any() const;

  // True once the native HDR waveform worker thread has been started (first valid submit).
  bool native_hdr_waveform_worker_running() const { return native_hdr_slot_ != nullptr; }
  bool native_hdr_scope_window_open() const;
  bool native_hdr_scope_resubmit_due_pending() const;
  void clear_native_hdr_scope_resubmit_due();
  bool native_hdr_scope_preview_retained(ScopeWindow::Type type) const;
  void set_native_hdr_compute_gate(bool armed);
  bool native_hdr_compute_entered();
  bool native_hdr_result_pending();
  bool native_hdr_scope_busy();
  uint64_t native_hdr_submit_count() const { return native_hdr_submit_seq_.load(std::memory_order_relaxed); }
  void wait_native_hdr_idle();

  // Fatal error handling for scope worker threads (e.g. bad filter options causing avfilter parse/config failures)
  bool has_fatal_error() const { return fatal_error_.load(std::memory_order_relaxed); }
  std::string fatal_error_message() const;

 private:
  struct WorkerState {
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    const AVFrame* left_frame_{nullptr};
    const AVFrame* right_frame_{nullptr};
    bool has_job_{false};
    bool stop_{false};
    uint64_t job_seq_{0};
    uint64_t done_seq_{0};
  };

  void create_window(size_t idx);
  void destroy_window(size_t idx);
  void start_worker(size_t idx);
  void stop_worker(size_t idx);
  void set_fatal_error(const std::string& message);

 private:
  const bool use_10_bpc_;
  const int display_number_;
  const bool native_hdr_;
  const ScopesConfig config_;

  std::array<std::unique_ptr<ScopeWindow>, ScopeWindow::kNumScopes> windows_;
  std::array<std::unique_ptr<WorkerState>, ScopeWindow::kNumScopes> workers_;
  std::array<uint64_t, ScopeWindow::kNumScopes> last_submitted_seq_{};

  std::atomic_bool fatal_error_{false};
  mutable std::mutex fatal_error_mutex_;
  std::string fatal_error_message_;

  struct NativeHdrWaveformSlot {
    std::mutex mutex_;
    std::condition_variable cv_;
    std::unique_ptr<hdr_scope_job::NativeHdrWaveformJob> pending_;
    hdr_scope_job::NativeHdrScopeCompleted completed_;
    bool completed_ready_{false};
    bool stop_{false};
    bool in_flight_{false};
    bool compute_entered_{false};
    std::thread thread_;
    bool scope_busy_locked() const;
  };

  std::atomic<uint64_t> native_hdr_epoch_{1};
  std::atomic<uint64_t> native_hdr_submit_seq_{0};
  std::atomic<bool> native_hdr_compute_gate_{false};
  uint64_t native_hdr_last_applied_seq_{0};
  std::unique_ptr<NativeHdrWaveformSlot> native_hdr_slot_;
  bool native_hdr_scope_resubmit_due_{false};

  void ensure_native_hdr_waveform_worker();
  void invalidate_native_hdr_waveform_for_close(size_t closed_idx);
  void invalidate_native_hdr_work_without_clearing_previews();
  void shutdown_native_hdr_waveform_worker();
  void native_hdr_waveform_worker_main();
  void update_native_hdr_updating_flag();
  uint8_t native_hdr_scope_output_mask() const;
};
