#include "video_compare.h"
#include <chrono>
#include <stdexcept>
#include "frame_metadata.h"
#include "hdr_native_scope_acceptance.h"

void VideoCompare::invalidate_native_hdr_scope() {
  if (!config_.native_hdr || scope_manager_ == nullptr) {
    return;
  }
  scope_manager_->bump_native_hdr_waveform_epoch();
  last_native_hdr_scope_submit_us_ = 0;
}

void VideoCompare::service_native_hdr_scope(const AVFrame* left_display_frame, const AVFrame* right_display_frame, const ScopeWindow::Roi& scope_window_roi, const int forward_navigate_frames,
                                            const bool allow_new_submit) {
  if (!config_.native_hdr || scope_manager_ == nullptr || left_display_frame == nullptr || right_display_frame == nullptr) {
    return;
  }
  const std::string left_key = FrameMetadata::require_key(left_display_frame);
  const std::string right_key = FrameMetadata::require_key(right_display_frame);
  const bool buffer_playing = display_->get_buffer_play_loop_mode() != Display::Loop::Off;
  const bool playing = hdr_scope_job::scope_playback_active(display_->get_play(), buffer_playing);
  const bool paused_forward_step = !playing && forward_navigate_frames > 0;
  const bool pause_edge = !playing && last_native_hdr_scope_playing_;
  if (pause_edge) {
    scope_manager_->clear_native_hdr_waveform_preview();
  }
  const bool force_paused_submit = !playing && (paused_forward_step || pause_edge);
  if (force_paused_submit) {
    last_native_hdr_scope_submit_us_ = 0;
  }
  last_native_hdr_scope_playing_ = playing;
  const int64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  const int64_t submit_interval_us = hdr_scope_job::scope_playback_submit_interval_us(buffer_playing);
  const bool interval_ok = !playing || last_native_hdr_scope_submit_us_ == 0 || (now_us - last_native_hdr_scope_submit_us_) >= submit_interval_us;
  const auto scope_sample = ScopeUpdateState::capture(left_display_frame, right_display_frame, scope_window_roi, display_->get_swap_left_right());
  const bool scope_set_resubmit_due = scope_manager_->native_hdr_scope_resubmit_due_pending();
  const bool scope_state_changed = scope_update_state_.has_changed(scope_sample) || scope_set_resubmit_due;
  if (hdr_scope_job::native_hdr_submit_allowed(allow_new_submit, scope_state_changed, force_paused_submit, interval_ok)) {
    // The displayed frames already identify the active rendition, crop, and swap.
    const int left_cw = FrameMetadata::get_original_width(left_display_frame, left_display_frame->width);
    const int left_ch = FrameMetadata::get_original_height(left_display_frame, left_display_frame->height);
    const int right_cw = FrameMetadata::get_original_width(right_display_frame, right_display_frame->width);
    const int right_ch = FrameMetadata::get_original_height(right_display_frame, right_display_frame->height);
    if (scope_manager_->submit_native_hdr_waveform_async(left_display_frame, right_display_frame, config_.conversion_fit, left_cw, left_ch, right_cw, right_ch, scope_window_roi, config_.scopes.width / 2,
                                                         config_.scopes.height, left_key, right_key, static_cast<float>(config_.sdr_white_nits))) {
      scope_update_state_.update(scope_sample);
      last_native_hdr_scope_submit_us_ = now_us;
      scope_manager_->clear_native_hdr_scope_resubmit_due();
    }
  }
  scope_manager_->poll_native_hdr_waveform_ready(left_key, right_key, playing, now_us);
  if (scope_manager_->has_fatal_error()) {
    throw std::runtime_error(scope_manager_->fatal_error_message());
  }
  scope_manager_->render_native_hdr_waveform_if_needed();
}

void VideoCompare::sync_native_hdr_roi_invalid(const ScopeWindow::Roi& roi) {
  const bool roi_valid = roi.w > 0 && roi.h > 0;
  if (roi_valid) {
    last_scope_roi_valid_ = true;
    return;
  }
  if (last_scope_roi_valid_) {
    invalidate_native_hdr_scope();
  }
  last_scope_roi_valid_ = false;
}

void VideoCompare::sync_native_hdr_scope_view(const ScopeWindow::Roi& scope_window_roi) {
  if (!config_.native_hdr) {
    return;
  }
  sync_native_hdr_roi_invalid(scope_window_roi);
  const bool roi_geometry_changed = last_native_hdr_scope_roi_tracked_ && (scope_window_roi.x != last_native_hdr_scope_roi_.x || scope_window_roi.y != last_native_hdr_scope_roi_.y ||
                                                                         scope_window_roi.w != last_native_hdr_scope_roi_.w || scope_window_roi.h != last_native_hdr_scope_roi_.h);
  if (roi_geometry_changed && scope_window_roi.w > 0 && scope_window_roi.h > 0) {
    invalidate_native_hdr_scope();
  }
  last_native_hdr_scope_roi_ = scope_window_roi;
  last_native_hdr_scope_roi_tracked_ = true;
  const bool swap = display_->get_swap_left_right();
  if (swap != last_scope_swap_left_right_) {
    invalidate_native_hdr_scope();
    last_scope_swap_left_right_ = swap;
  }
  scope_manager_->render_native_hdr_waveform_if_needed();
}
