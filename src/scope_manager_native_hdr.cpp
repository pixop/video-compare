#include "scope_manager.h"
#include "hdr_luminance_histogram.h"
#include "hdr_luminance_waveform.h"
#include "hdr_vectorscope.h"
#include "hdr_native_scope_acceptance.h"
#include "hdr_scope_waveform_result.h"
#include "hdr_scope_job.h"
#include <chrono>
#include <utility>

bool ScopeManager::NativeHdrWaveformSlot::scope_busy_locked() const {
  return pending_ != nullptr || in_flight_;
}

bool ScopeManager::native_hdr_scope_window_open() const {
  const size_t waveform_idx = ScopeWindow::index(ScopeWindow::Type::Waveform);
  const size_t histogram_idx = ScopeWindow::index(ScopeWindow::Type::Histogram);
  const size_t vectorscope_idx = ScopeWindow::index(ScopeWindow::Type::Vectorscope);
  return windows_[waveform_idx] != nullptr || windows_[histogram_idx] != nullptr || windows_[vectorscope_idx] != nullptr;
}

uint8_t ScopeManager::native_hdr_scope_output_mask() const {
  uint8_t mask = 0;
  if (windows_[ScopeWindow::index(ScopeWindow::Type::Waveform)]) {
    mask |= hdr_scope_job::kNativeHdrOutputWaveform;
  }
  if (windows_[ScopeWindow::index(ScopeWindow::Type::Histogram)]) {
    mask |= hdr_scope_job::kNativeHdrOutputHistogram;
  }
  if (windows_[ScopeWindow::index(ScopeWindow::Type::Vectorscope)]) {
    mask |= hdr_scope_job::kNativeHdrOutputVectorscope;
  }
  return mask;
}

void ScopeManager::update_native_hdr_updating_flag() {
  if (!native_hdr_slot_) {
    return;
  }
  bool busy = false;
  {
    std::lock_guard<std::mutex> lk(native_hdr_slot_->mutex_);
    busy = native_hdr_slot_->scope_busy_locked();
  }
  const size_t waveform_idx = ScopeWindow::index(ScopeWindow::Type::Waveform);
  const size_t histogram_idx = ScopeWindow::index(ScopeWindow::Type::Histogram);
  const size_t vectorscope_idx = ScopeWindow::index(ScopeWindow::Type::Vectorscope);
  if (windows_[waveform_idx]) {
    windows_[waveform_idx]->set_native_hdr_preview_updating(busy);
  }
  if (windows_[histogram_idx]) {
    windows_[histogram_idx]->set_native_hdr_preview_updating(busy);
  }
  if (windows_[vectorscope_idx]) {
    windows_[vectorscope_idx]->set_native_hdr_preview_updating(busy);
  }
}

void ScopeManager::clear_native_hdr_waveform_preview() {
  const size_t waveform_idx = ScopeWindow::index(ScopeWindow::Type::Waveform);
  const size_t histogram_idx = ScopeWindow::index(ScopeWindow::Type::Histogram);
  const size_t vectorscope_idx = ScopeWindow::index(ScopeWindow::Type::Vectorscope);
  if (windows_[waveform_idx]) {
    windows_[waveform_idx]->clear_native_hdr_preview();
  }
  if (windows_[histogram_idx]) {
    windows_[histogram_idx]->clear_native_hdr_preview();
  }
  if (windows_[vectorscope_idx]) {
    windows_[vectorscope_idx]->clear_native_hdr_preview();
  }
}

void ScopeManager::invalidate_native_hdr_work_without_clearing_previews() {
  if (!native_hdr_) {
    return;
  }
  native_hdr_epoch_.fetch_add(1, std::memory_order_relaxed);
  native_hdr_last_applied_seq_ = 0;
  if (native_hdr_slot_) {
    std::lock_guard<std::mutex> lk(native_hdr_slot_->mutex_);
    native_hdr_slot_->pending_.reset();
    native_hdr_slot_->completed_ = hdr_scope_job::NativeHdrScopeCompleted{};
    native_hdr_slot_->completed_ready_ = false;
  }
  update_native_hdr_updating_flag();
}

void ScopeManager::bump_native_hdr_waveform_epoch() {
  if (!native_hdr_) {
    return;
  }
  invalidate_native_hdr_work_without_clearing_previews();
  clear_native_hdr_waveform_preview();
}

bool ScopeManager::native_hdr_scope_resubmit_due_pending() const { return native_hdr_scope_resubmit_due_; }

void ScopeManager::clear_native_hdr_scope_resubmit_due() { native_hdr_scope_resubmit_due_ = false; }

bool ScopeManager::native_hdr_scope_preview_retained(const ScopeWindow::Type type) const {
  const size_t idx = ScopeWindow::index(type);
  if (!windows_[idx]) {
    return false;
  }
  return windows_[idx]->native_hdr_preview_retained();
}

void ScopeManager::ensure_native_hdr_waveform_worker() {
  if (!native_hdr_) {
    return;
  }
  if (native_hdr_slot_) {
    return;
  }
  native_hdr_slot_ = std::make_unique<NativeHdrWaveformSlot>();
  native_hdr_slot_->thread_ = std::thread([this]() { native_hdr_waveform_worker_main(); });
}

void ScopeManager::invalidate_native_hdr_waveform_for_close(const size_t closed_idx) {
  if (!native_hdr_) {
    return;
  }
  invalidate_native_hdr_work_without_clearing_previews();
  if (windows_[closed_idx]) {
    windows_[closed_idx]->clear_native_hdr_preview();
  }
  if (native_hdr_scope_window_open()) {
    native_hdr_scope_resubmit_due_ = true;
  }
}

void ScopeManager::shutdown_native_hdr_waveform_worker() {
  if (!native_hdr_slot_) {
    return;
  }
  NativeHdrWaveformSlot* slot = native_hdr_slot_.get();
  {
    std::lock_guard<std::mutex> lk(slot->mutex_);
    slot->stop_ = true;
    slot->pending_.reset();
    slot->completed_ = hdr_scope_job::NativeHdrScopeCompleted{};
    slot->completed_ready_ = false;
  }
  slot->cv_.notify_all();
  if (slot->thread_.joinable()) {
    slot->thread_.join();
  }
  native_hdr_slot_.reset();
}

void ScopeManager::native_hdr_waveform_worker_main() {
  // Drop reused pools before this thread returns. Their thread_local destructors would
  // otherwise join workers during MinGW DLL_THREAD_DETACH and deadlock on the loader lock.
  struct ReleaseRowWorkerPools {
    ~ReleaseRowWorkerPools() {
      hdr_luminance_histogram::release_histogram_row_workers();
      hdr_luminance_waveform::release_waveform_row_workers();
      hdr_vectorscope::release_vectorscope_row_workers();
    }
  } release_row_worker_pools;

  NativeHdrWaveformSlot* slot = native_hdr_slot_.get();
  while (true) {
    std::unique_ptr<hdr_scope_job::NativeHdrWaveformJob> job;
    {
      std::unique_lock<std::mutex> lk(slot->mutex_);
      slot->cv_.wait(lk, [&]() { return slot->stop_ || slot->pending_ != nullptr; });
      if (slot->stop_) {
        break;
      }
      job = std::move(slot->pending_);
      slot->in_flight_ = true;
      slot->compute_entered_ = true;
      slot->cv_.notify_all();
      slot->cv_.wait(lk, [&]() { return slot->stop_ || !native_hdr_compute_gate_.load(std::memory_order_relaxed); });
      if (slot->stop_) {
        slot->in_flight_ = false;
        slot->compute_entered_ = false;
        break;
      }
    }
    if (!job) {
      continue;
    }

    const uint64_t job_epoch = job->epoch;
    const uint8_t output_mask = job->output_mask;
    hdr_scope_job::NativeHdrScopeCompleted result;
    try {
      hdr_scope_job::compute_native_hdr_scope_job(*job, result);
    } catch (const std::exception& e) {
      set_fatal_error(std::string("HDR native scope error: ") + e.what());
      {
        std::lock_guard<std::mutex> lk(slot->mutex_);
        slot->stop_ = true;
        slot->in_flight_ = false;
        slot->compute_entered_ = false;
      }
      slot->cv_.notify_all();
      break;
    }

    job->left.clear();
    job->right.clear();

    const int64_t completed_at_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if ((output_mask & hdr_scope_job::kNativeHdrOutputWaveform) != 0) {
      result.waveform.completed_at_us = completed_at_us;
    }
    if ((output_mask & hdr_scope_job::kNativeHdrOutputHistogram) != 0) {
      result.histogram.completed_at_us = completed_at_us;
    }
    if ((output_mask & hdr_scope_job::kNativeHdrOutputVectorscope) != 0) {
      result.vectorscope.completed_at_us = completed_at_us;
    }

    bool any_ok = false;
    if ((output_mask & hdr_scope_job::kNativeHdrOutputWaveform) != 0 && result.waveform.ok) {
      any_ok = true;
    }
    if ((output_mask & hdr_scope_job::kNativeHdrOutputHistogram) != 0 && result.histogram.ok) {
      any_ok = true;
    }
    if ((output_mask & hdr_scope_job::kNativeHdrOutputVectorscope) != 0 && result.vectorscope.ok) {
      any_ok = true;
    }

    {
      std::lock_guard<std::mutex> lk(slot->mutex_);
      slot->in_flight_ = false;
      slot->compute_entered_ = false;
      const uint64_t live_epoch = native_hdr_epoch_.load(std::memory_order_relaxed);
      if (hdr_scope_job::should_publish_native_hdr_result(job_epoch, live_epoch, any_ok)) {
        slot->completed_ = std::move(result);
        slot->completed_ready_ = true;
      }
      slot->cv_.notify_all();
    }
  }
}

void ScopeManager::set_native_hdr_compute_gate(const bool armed) {
  if (native_hdr_slot_ == nullptr) {
    native_hdr_compute_gate_.store(armed, std::memory_order_relaxed);
    return;
  }
  std::lock_guard<std::mutex> lk(native_hdr_slot_->mutex_);
  native_hdr_compute_gate_.store(armed, std::memory_order_relaxed);
  native_hdr_slot_->cv_.notify_all();
}

bool ScopeManager::native_hdr_compute_entered() {
  if (native_hdr_slot_ == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lk(native_hdr_slot_->mutex_);
  return native_hdr_slot_->compute_entered_;
}

bool ScopeManager::native_hdr_result_pending() {
  if (native_hdr_slot_ == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lk(native_hdr_slot_->mutex_);
  return native_hdr_slot_->completed_ready_;
}

bool ScopeManager::native_hdr_scope_busy() {
  if (native_hdr_slot_ == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lk(native_hdr_slot_->mutex_);
  return native_hdr_slot_->scope_busy_locked();
}

void ScopeManager::wait_native_hdr_idle() {
  if (native_hdr_slot_ == nullptr) {
    return;
  }
  std::unique_lock<std::mutex> lk(native_hdr_slot_->mutex_);
  native_hdr_slot_->cv_.wait(lk, [&]() { return native_hdr_slot_->stop_ || !native_hdr_slot_->scope_busy_locked(); });
}

bool ScopeManager::submit_native_hdr_waveform_async(const AVFrame* left, const AVFrame* right, const ConversionFit fit, const int left_content_w, const int left_content_h, const int right_content_w,
                                                    const int right_content_h, const ScopeWindow::Roi& roi, const int pane_width, const int pane_height, const std::string& left_key,
                                                    const std::string& right_key, const float sdr_white_nits) {
  if (!native_hdr_) {
    return false;
  }
  const uint8_t output_mask = native_hdr_scope_output_mask();
  if (output_mask == 0) {
    return false;
  }
  if (roi.w <= 0 || roi.h <= 0) {
    return false;
  }
  auto job = std::make_unique<hdr_scope_job::NativeHdrWaveformJob>();
  job->epoch = native_hdr_epoch_.load(std::memory_order_relaxed);
  job->submit_seq = native_hdr_submit_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
  job->left_key = left_key;
  job->right_key = right_key;
  job->roi_x = roi.x;
  job->roi_y = roi.y;
  job->roi_w = roi.w;
  job->roi_h = roi.h;
  job->fit = fit;
  job->left_content_w = left_content_w;
  job->left_content_h = left_content_h;
  job->right_content_w = right_content_w;
  job->right_content_h = right_content_h;
  job->pane_width = pane_width;
  job->pane_height = pane_height;
  job->output_mask = output_mask;
  job->sdr_white_nits = sdr_white_nits;
  if (!hdr_scope_job::fill_frame_refs(*job, left, right)) {
    return false;
  }
  ensure_native_hdr_waveform_worker();
  if (!native_hdr_slot_) {
    return false;
  }
  NativeHdrWaveformSlot* slot = native_hdr_slot_.get();
  {
    std::lock_guard<std::mutex> lk(slot->mutex_);
    slot->pending_ = std::move(job);
  }
  slot->cv_.notify_all();
  update_native_hdr_updating_flag();
  return true;
}

void ScopeManager::render_native_hdr_waveform_if_needed() {
  const size_t waveform_idx = ScopeWindow::index(ScopeWindow::Type::Waveform);
  const size_t histogram_idx = ScopeWindow::index(ScopeWindow::Type::Histogram);
  const size_t vectorscope_idx = ScopeWindow::index(ScopeWindow::Type::Vectorscope);
  if (auto& window = windows_[waveform_idx]) {
    if (native_hdr_ && window->native_hdr_should_present()) {
      window->render();
    }
  }
  if (auto& window = windows_[histogram_idx]) {
    if (native_hdr_ && window->native_hdr_should_present()) {
      window->render();
    }
  }
  if (auto& window = windows_[vectorscope_idx]) {
    if (native_hdr_ && window->native_hdr_should_present()) {
      window->render();
    }
  }
}

bool ScopeManager::poll_native_hdr_waveform_ready(const std::string& expected_left_key, const std::string& expected_right_key, const bool playing, const int64_t now_us) {
  if (!native_hdr_slot_) {
    return false;
  }
  const size_t waveform_idx = ScopeWindow::index(ScopeWindow::Type::Waveform);
  const size_t histogram_idx = ScopeWindow::index(ScopeWindow::Type::Histogram);
  const size_t vectorscope_idx = ScopeWindow::index(ScopeWindow::Type::Vectorscope);
  ScopeWindow* waveform_window = windows_[waveform_idx].get();
  ScopeWindow* histogram_window = windows_[histogram_idx].get();
  ScopeWindow* vectorscope_window = windows_[vectorscope_idx].get();
  if (!waveform_window && !histogram_window && !vectorscope_window) {
    update_native_hdr_updating_flag();
    return false;
  }

  hdr_scope_job::NativeHdrScopeCompleted result;
  bool have_result = false;
  {
    std::lock_guard<std::mutex> lk(native_hdr_slot_->mutex_);
    if (native_hdr_slot_->completed_ready_) {
      result = std::move(native_hdr_slot_->completed_);
      native_hdr_slot_->completed_ready_ = false;
      have_result = true;
    }
  }

  bool applied = false;
  if (have_result) {
    hdr_scope_job::NativeHdrResultAcceptance acceptance;
    acceptance.playing = playing;
    acceptance.live_epoch = native_hdr_epoch_.load(std::memory_order_relaxed);
    acceptance.last_applied_submit_seq = native_hdr_last_applied_seq_;
    acceptance.expected_left_key = &expected_left_key;
    acceptance.expected_right_key = &expected_right_key;
    acceptance.now_us = now_us;
    acceptance.playing_max_result_age_us = 0;

    uint64_t applied_seq = native_hdr_last_applied_seq_;
    if (waveform_window && result.waveform.ok && hdr_scope_job::accept_native_hdr_waveform_result(result.waveform, acceptance)) {
      applied_seq = std::max(applied_seq, result.waveform.submit_seq);
      waveform_window->apply_native_hdr_waveform_result(std::move(result.waveform));
      applied = true;
    }
    if (histogram_window && result.histogram.ok && hdr_scope_job::accept_native_hdr_histogram_result(result.histogram, acceptance)) {
      applied_seq = std::max(applied_seq, result.histogram.submit_seq);
      histogram_window->apply_native_hdr_histogram_result(std::move(result.histogram));
      applied = true;
    }
    if (vectorscope_window && result.vectorscope.ok && hdr_scope_job::accept_native_hdr_vectorscope_result(result.vectorscope, acceptance)) {
      applied_seq = std::max(applied_seq, result.vectorscope.submit_seq);
      vectorscope_window->apply_native_hdr_vectorscope_result(std::move(result.vectorscope));
      applied = true;
    }
    if (applied_seq > native_hdr_last_applied_seq_) {
      native_hdr_last_applied_seq_ = applied_seq;
    }
  }
  update_native_hdr_updating_flag();
  return applied;
}