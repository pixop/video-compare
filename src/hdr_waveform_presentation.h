#pragma once
#include "hdr_scope_presentation.h"

class HdrWaveformPresentation final : public hdr_scope::Preview<hdr_scope_job::NativeHdrWaveformResult> {
 public:
  explicit HdrWaveformPresentation(const hdr_scope::WaveformOptions& options) : options_(options) {}

 private:
  void draw(hdr_scope::Canvas& canvas) override;
  void draw_peaks(hdr_scope::Canvas& canvas, const hdr_luminance_waveform::PaneStats& stats, int plot, const SDL_FRect& src, const SDL_FRect& dst, bool overlay);
  hdr_scope::WaveformOptions options_;
  hdr_scope::Texture texture_;
  std::vector<SDL_FRect> peaks_;
  hdr_scope::OverlayRects overlay_;
};
