#pragma once
#include "hdr_scope_presentation.h"

class HdrWaveformPresentation final : public hdr_scope::Preview<hdr_scope_job::NativeHdrWaveformResult> {
 public:
  explicit HdrWaveformPresentation(const hdr_scope::WaveformOptions& options) : options_(options) {}

 private:
  void draw(hdr_scope::Canvas& canvas) override;
  void draw_peaks(hdr_scope::Canvas& canvas, const std::vector<int>& rows, int offset, int columns, const SDL_FRect& dst, SDL_Color trace, bool over);
  hdr_scope::WaveformOptions options_;
  hdr_scope::Texture texture_;
  std::vector<SDL_FRect> peaks_;
};
