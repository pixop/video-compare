#pragma once
#include "hdr_scope_presentation.h"

class HdrVectorscopePresentation final : public hdr_scope::Preview<hdr_scope_job::NativeHdrVectorscopeResult> {
 public:
  explicit HdrVectorscopePresentation(const hdr_scope::VectorscopeOptions& options) : Preview("Vectorscope (HDR BT.2020 Cb/Cr signal)"), options_(options) {}

 private:
  void draw(hdr_scope::Canvas& canvas) override;
  hdr_scope::VectorscopeOptions options_;
  std::array<std::vector<SDL_FRect>, 221> traces_;
};
