#include "scope_manager.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <utility>
#include "scope_window.h"
#include "sdl_event_info.h"

static const std::string& get_scope_filter_options(const ScopesConfig& config, const ScopeWindow::Type type) {
  switch (type) {
    case ScopeWindow::Type::Histogram:
      return config.histogram_options;
    case ScopeWindow::Type::Vectorscope:
      return config.vectorscope_options;
    case ScopeWindow::Type::Waveform:
      return config.waveform_options;
  }

  return config.histogram_options;
}

static ScopeColorMode get_scope_color_mode(const ScopeColorModes& modes, const ScopeWindow::Type type) {
  switch (type) {
    case ScopeWindow::Type::Histogram:
      return modes.histogram;
    case ScopeWindow::Type::Vectorscope:
      return modes.vectorscope;
    case ScopeWindow::Type::Waveform:
      return modes.waveform;
  }

  return modes.histogram;
}

static std::unique_ptr<ScopeWindow> make_scope_window(const ScopesConfig& config, bool use_10_bpc, int display_number, ScopeWindow::Type type, bool native_hdr) {
  const bool square_panes = native_hdr && type == ScopeWindow::Type::Vectorscope && !config.size_explicit;

  return std::make_unique<ScopeWindow>(
      type,
      square_panes ? 400 : config.width / 2,
      square_panes ? 432 : config.height,
      config.always_on_top,
      display_number,
      use_10_bpc,
      get_scope_color_mode(native_hdr ? config.hdr.color_modes : config.sdr_color_modes, type),
      get_scope_filter_options(config, type),
      native_hdr,
      config.hdr);
}

ScopeManager::ScopeManager(const ScopesConfig& config, const bool use_10_bpc, const int display_number, const bool native_hdr) : use_10_bpc_(use_10_bpc), display_number_(display_number), native_hdr_(native_hdr), config_(config) {
  auto maybe_add = [&](const bool enabled, const ScopeWindow::Type type) {
    if (!enabled) {
      return;
    }

    const size_t idx = ScopeWindow::index(type);
    create_window(idx);
    start_worker(idx);
  };

  maybe_add(config.histogram, ScopeWindow::Type::Histogram);
  maybe_add(config.vectorscope, ScopeWindow::Type::Vectorscope);
  maybe_add(config.waveform, ScopeWindow::Type::Waveform);
}

ScopeManager::~ScopeManager() {
  if (native_hdr_) {
    shutdown_native_hdr_waveform_worker();
  }

  for (size_t idx = 0; idx < ScopeWindow::kNumScopes; ++idx) {
    stop_worker(idx);
    destroy_window(idx);
  }
}

std::string ScopeManager::fatal_error_message() const {
  std::lock_guard<std::mutex> lk(fatal_error_mutex_);

  return fatal_error_message_;
}

void ScopeManager::set_fatal_error(const std::string& message) {
  bool expected = false;

  if (!fatal_error_.compare_exchange_strong(expected, true, std::memory_order_relaxed)) {
    return;
  }

  std::lock_guard<std::mutex> lk(fatal_error_mutex_);

  fatal_error_message_ = message;
}

bool ScopeManager::handle_event(const SDL_Event& event) {
  const uint32_t event_window_id = SDLEventInfo::window_id(event);
  if (event_window_id == 0) {
    return false;
  }

  for (auto& window : windows_) {
    if (window && window->window_id() == event_window_id) {
      return window->handle_event(event);
    }
  }

  return false;
}

bool ScopeManager::request_toggle(ScopeWindow::Type type) {
  const size_t idx = ScopeWindow::index(type);

  if (windows_[idx]) {
    stop_worker(idx);
    destroy_window(idx);
    return false;
  }

  create_window(idx);
  start_worker(idx);

  if (native_hdr_) {
    bump_native_hdr_waveform_epoch();
    native_hdr_scope_resubmit_due_ = true;
  }

  return true;
}

void ScopeManager::set_roi(const ScopeWindow::Roi& roi, const int canvas_width, const int canvas_height) {
  for (auto& window : windows_) {
    if (window) {
      window->set_roi(roi, canvas_width, canvas_height);
    }
  }
}

void ScopeManager::reconcile() {
  for (size_t idx = 0; idx < windows_.size(); ++idx) {
    auto& window = windows_[idx];
    auto& worker = workers_[idx];

    if (window && window->close_requested()) {
      stop_worker(idx);
      destroy_window(idx);
      continue;
    }

    if (window && !worker) {
      start_worker(idx);
    } else if (!window && worker) {
      stop_worker(idx);
    }
  }
}

void ScopeManager::submit_jobs(const AVFrame* left_frame, const AVFrame* right_frame) {
  for (size_t idx = 0; idx < windows_.size(); ++idx) {
    auto& window = windows_[idx];
    auto& worker = workers_[idx];

    if (window && worker) {
      std::lock_guard<std::mutex> lk(worker->mutex_);

      worker->left_frame_ = left_frame;
      worker->right_frame_ = right_frame;
      worker->job_seq_++;
      worker->has_job_ = true;

      last_submitted_seq_[idx] = worker->job_seq_;
      worker->cv_.notify_all();
    } else {
      last_submitted_seq_[idx] = 0;
    }
  }
}

void ScopeManager::wait_all() {
  for (size_t idx = 0; idx < workers_.size(); ++idx) {
    auto& worker = workers_[idx];
    const uint64_t target_seq = last_submitted_seq_[idx];

    if (worker && target_seq != 0) {
      std::unique_lock<std::mutex> lk(worker->mutex_);
      worker->cv_.wait(lk, [&]() { return worker->done_seq_ >= target_seq || worker->stop_; });
    }
  }
}

void ScopeManager::render_all() {
  for (auto& window : windows_) {
    if (window) {
      window->render();
    }
  }
}

bool ScopeManager::consume_refresh_request() {
  bool requested = false;

  for (auto& window : windows_) {
    if (window && window->consume_refresh_request()) {
      requested = true;
    }
  }

  return requested;
}

bool ScopeManager::has_any() const {
  for (const auto& window : windows_) {
    if (window) {
      return true;
    }
  }

  return false;
}

void ScopeManager::create_window(const size_t idx) {
  windows_[idx] = make_scope_window(config_, use_10_bpc_, display_number_, ScopeWindow::type_for_index(idx), native_hdr_);
}

void ScopeManager::destroy_window(const size_t idx) {
  windows_[idx].reset();
}

void ScopeManager::start_worker(const size_t idx) {
  if (workers_[idx]) {
    return;
  }

  if (native_hdr_ && (idx == ScopeWindow::index(ScopeWindow::Type::Waveform) || idx == ScopeWindow::index(ScopeWindow::Type::Histogram) || idx == ScopeWindow::index(ScopeWindow::Type::Vectorscope))) {
    // Native HDR scope jobs use submit_native_hdr_waveform_async; defer the FFmpeg worker thread.
    return;
  }

  workers_[idx] = std::make_unique<WorkerState>();

  auto* worker_state = workers_[idx].get();

  worker_state->thread_ = std::thread([this, idx, worker_state]() {
    while (true) {
      const AVFrame* left_frame_local = nullptr;
      const AVFrame* right_frame_local = nullptr;
      uint64_t seq = 0;

      {
        std::unique_lock<std::mutex> lk(worker_state->mutex_);
        worker_state->cv_.wait(lk, [&]() { return worker_state->has_job_ || worker_state->stop_; });

        if (worker_state->stop_) {
          break;
        }

        left_frame_local = worker_state->left_frame_;
        right_frame_local = worker_state->right_frame_;
        seq = worker_state->job_seq_;
        worker_state->has_job_ = false;
      }

      auto& win = windows_[idx];

      if (win) {
        try {
          if (!win->close_requested()) {
            win->prepare(left_frame_local, right_frame_local);
          }
        } catch (const std::exception& e) {
          set_fatal_error(std::string("Scope filtergraph error (") + ScopeWindow::type_to_string(win->get_type()) + "): " + e.what());

          {
            std::lock_guard<std::mutex> lk(worker_state->mutex_);
            worker_state->done_seq_ = seq;
          }

          worker_state->cv_.notify_all();
          break;
        }
      }

      {
        std::lock_guard<std::mutex> lk(worker_state->mutex_);
        worker_state->done_seq_ = seq;
      }

      worker_state->cv_.notify_all();
    }
  });
}

void ScopeManager::stop_worker(const size_t idx) {
  if (native_hdr_ && (idx == ScopeWindow::index(ScopeWindow::Type::Waveform) || idx == ScopeWindow::index(ScopeWindow::Type::Histogram) || idx == ScopeWindow::index(ScopeWindow::Type::Vectorscope))) {
    invalidate_native_hdr_waveform_for_close(idx);
    return;
  }

  auto& worker_state_ptr = workers_[idx];

  if (!worker_state_ptr) {
    return;
  }

  {
    std::lock_guard<std::mutex> lk(worker_state_ptr->mutex_);

    worker_state_ptr->stop_ = true;
    worker_state_ptr->cv_.notify_all();
  }

  if (worker_state_ptr->thread_.joinable()) {
    worker_state_ptr->thread_.join();
  }

  workers_[idx].reset();
}
