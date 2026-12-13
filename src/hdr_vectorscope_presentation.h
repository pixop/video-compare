#pragma once

#include "hdr_vectorscope.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct SDL_Renderer;
struct SDL_Texture;

namespace hdr_scope_job {
struct NativeHdrVectorscopeResult;
}

class HdrVectorscopePresentation {
 public:
  HdrVectorscopePresentation();
  ~HdrVectorscopePresentation();
  HdrVectorscopePresentation(const HdrVectorscopePresentation&) = delete;
  HdrVectorscopePresentation& operator=(const HdrVectorscopePresentation&) = delete;

  void apply(hdr_scope_job::NativeHdrVectorscopeResult&& result);
  void clear_preview();
  void set_updating(bool updating);
  void set_visible(bool visible);
  void request_repaint() { needs_repaint_ = true; }
  bool needs_repaint() const { return needs_repaint_; }
  bool has_preview() const { return vectorscope_data_valid_; }
  std::string title() const;
  SDL_Texture* texture_for_present(SDL_Renderer* renderer);
  void draw(SDL_Renderer* renderer, int drawable_w, int drawable_h);

 private:
  struct LabelTextures;
  std::unique_ptr<LabelTextures> labels_;
  SDL_Texture* texture_{nullptr};
  int texture_width_{0};
  int texture_height_{0};
  bool valid_texture_{false};
  std::vector<uint8_t> cached_rgb_;
  int cached_width_{0};
  int cached_height_{0};
  int cached_pane_w_{0};
  hdr_vectorscope::VectorscopeData cached_raster_data_{};
  bool raster_cache_valid_{false};
  bool texture_upload_pending_{false};
  hdr_vectorscope::VectorscopeData vectorscope_data_{};
  bool vectorscope_data_valid_{false};
  std::string left_unavailable_reason_;
  std::string right_unavailable_reason_;
  std::string title_suffix_;
  bool updating_{false};
  bool visible_{false};
  bool needs_repaint_{true};
};