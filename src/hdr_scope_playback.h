#pragma once

#include "conversion_geometry.h"
#include "scope_window.h"
#include <cstdint>
#include <string>

class ScopeManager;
struct AVFrame;

namespace hdr_scope_playback {

// Mutable native-scope playback state. VideoCompare forwards seek, swap, ROI,
// rendition, and frame service through these functions so tests can run the same path.
struct Session {
  struct Sample {
    std::string left_frame_key;
    std::string right_frame_key;
    ScopeWindow::Roi roi{0, 0, 0, 0};
    bool swapped{false};

    bool operator==(const Sample& other) const {
      const bool same_frame_keys = left_frame_key == other.left_frame_key && right_frame_key == other.right_frame_key;
      const bool same_roi = roi.x == other.roi.x && roi.y == other.roi.y && roi.w == other.roi.w && roi.h == other.roi.h;
      return same_frame_keys && same_roi && swapped == other.swapped;
    }
  };

  bool has_sample_changed(const Sample& sample) const { return !sample_initialized_ || !(sample == sample_); }
  void update_sample(const Sample& sample) {
    sample_ = sample;
    sample_initialized_ = true;
  }
  void reset_sample() { sample_initialized_ = false; }

  int64_t last_submit_us{0};
  bool last_playing{false};
  // Stays set after a preview clear or a forced refresh until a replacement job is submitted.
  // Poll-only ticks and empty ROIs must not drop it when the cached sample is unchanged.
  bool refresh_pending{false};
  bool last_roi_valid{true};
  bool last_swap{false};
  ScopeWindow::Roi last_roi{0, 0, 0, 0};
  bool last_roi_tracked{false};

 private:
  Sample sample_{};
  bool sample_initialized_{false};
};

void note_scope_set_changed(Session& session);
void invalidate(Session& session, ScopeManager& manager, bool native_hdr);
void sync_view(Session& session, ScopeManager& manager, const ScopeWindow::Roi& roi, bool swapped, bool native_hdr);
void service(Session& session, ScopeManager& manager, const AVFrame* left, const AVFrame* right, const ScopeWindow::Roi& roi, ConversionFit fit, int pane_width, int pane_height,
             float sdr_white_nits, bool decoder_playing, bool buffer_playing, bool swapped, int forward_navigate_frames, bool allow_new_submit, int64_t now_us);

}  // namespace hdr_scope_playback
