#include "hdr_scope_playback.h"
#include "frame_metadata.h"
#include "hdr_native_scope_acceptance.h"
#include "scope_manager.h"
#include <stdexcept>

namespace hdr_scope_playback {

void note_scope_set_changed(Session& session) {
  session.reset_sample();
  session.last_submit_us = 0;
}

void invalidate(Session& session, ScopeManager& manager, const bool native_hdr) {
  if (!native_hdr) {
    return;
  }
  manager.bump_native_hdr_waveform_epoch();
  session.last_submit_us = 0;
  session.refresh_pending = true;
}

namespace {

void sync_roi_invalid(Session& session, ScopeManager& manager, const ScopeWindow::Roi& roi, const bool native_hdr) {
  const bool roi_valid = roi.w > 0 && roi.h > 0;
  if (roi_valid) {
    session.last_roi_valid = true;
    return;
  }
  if (session.last_roi_valid) {
    invalidate(session, manager, native_hdr);
  }
  session.last_roi_valid = false;
}

}  // namespace

void sync_view(Session& session, ScopeManager& manager, const ScopeWindow::Roi& roi, const bool swapped, const bool native_hdr) {
  if (!native_hdr) {
    return;
  }
  sync_roi_invalid(session, manager, roi, native_hdr);
  const bool roi_geometry_changed = session.last_roi_tracked && (roi.x != session.last_roi.x || roi.y != session.last_roi.y || roi.w != session.last_roi.w || roi.h != session.last_roi.h);
  if (roi_geometry_changed && roi.w > 0 && roi.h > 0) {
    invalidate(session, manager, native_hdr);
  }
  session.last_roi = roi;
  session.last_roi_tracked = true;
  if (swapped != session.last_swap) {
    invalidate(session, manager, native_hdr);
    session.last_swap = swapped;
  }
  manager.render_native_hdr_waveform_if_needed();
}

void service(Session& session, ScopeManager& manager, const AVFrame* left, const AVFrame* right, const ScopeWindow::Roi& roi, const ConversionFit fit, const int pane_width, const int pane_height,
             const float sdr_white_nits, const bool decoder_playing, const bool buffer_playing, const bool swapped, const int forward_navigate_frames, const bool allow_new_submit,
             const int64_t now_us) {
  if (left == nullptr || right == nullptr) {
    return;
  }
  const std::string left_key = FrameMetadata::require_key(left);
  const std::string right_key = FrameMetadata::require_key(right);
  const bool playing = hdr_scope_job::scope_playback_active(decoder_playing, buffer_playing);
  const bool paused_forward_step = !playing && forward_navigate_frames > 0;
  const bool pause_edge = !playing && session.last_playing;
  if (pause_edge) {
    manager.clear_native_hdr_waveform_preview();
    session.refresh_pending = true;
  }
  const bool force_paused_submit = !playing && (paused_forward_step || pause_edge);
  if (force_paused_submit) {
    session.last_submit_us = 0;
    session.refresh_pending = true;
  }
  session.last_playing = playing;
  const int64_t submit_interval_us = hdr_scope_job::scope_playback_submit_interval_us(buffer_playing);
  const Session::Sample scope_sample{left_key, right_key, roi, swapped};
  const bool scope_set_resubmit_due = manager.native_hdr_scope_resubmit_due_pending();
  // A close leaves this flag set without waiting for the playback interval. At EOF the frames
  // stop changing, so a later idle tick will not repaint; this eligible repaint has to submit.
  const bool interval_ok = !playing || scope_set_resubmit_due || session.last_submit_us == 0 || (now_us - session.last_submit_us) >= submit_interval_us;
  const bool scope_state_changed = session.has_sample_changed(scope_sample) || scope_set_resubmit_due || session.refresh_pending;
  if (hdr_scope_job::native_hdr_submit_allowed(allow_new_submit, scope_state_changed, force_paused_submit, interval_ok)) {
    const int left_cw = FrameMetadata::get_original_width(left, left->width);
    const int left_ch = FrameMetadata::get_original_height(left, left->height);
    const int right_cw = FrameMetadata::get_original_width(right, right->width);
    const int right_ch = FrameMetadata::get_original_height(right, right->height);
    if (manager.submit_native_hdr_waveform_async(left, right, fit, left_cw, left_ch, right_cw, right_ch, roi, pane_width, pane_height, left_key, right_key, sdr_white_nits)) {
      session.update_sample(scope_sample);
      session.last_submit_us = now_us;
      manager.clear_native_hdr_scope_resubmit_due();
      session.refresh_pending = false;
    }
  }
  manager.poll_native_hdr_waveform_ready(left_key, right_key, playing, now_us);
  if (manager.has_fatal_error()) {
    throw std::runtime_error(manager.fatal_error_message());
  }
  manager.render_native_hdr_waveform_if_needed();
}

}  // namespace hdr_scope_playback
