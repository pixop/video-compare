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
  // Headless CI dummy video does not report HiDPI scale; <= 0 clears override.
  void set_label_display_scale_override(float scale);
  float label_display_scale(SDL_Renderer* renderer) const;

 private:
  struct LabelTextures;
  std::unique_ptr<LabelTextures> labels_;
  SDL_Texture* texture_{nullptr};
  int texture_width_{0};
  int texture_height_{0};
  bool valid_texture_{false};
  std::vector<uint8_t> pending_rgb_;
  int pending_width_{0};
  int pending_height_{0};
  hdr_vectorscope::VectorscopeData vectorscope_data_{};
  bool vectorscope_data_valid_{false};
  AVColorTransferCharacteristic left_trc_{AVCOL_TRC_UNSPECIFIED};
  AVColorTransferCharacteristic right_trc_{AVCOL_TRC_UNSPECIFIED};
  std::string title_suffix_;
  bool updating_{false};
  bool visible_{false};
  bool needs_repaint_{true};
  float label_display_scale_override_{0.0F};
};