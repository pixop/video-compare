#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct SDL_Renderer;
struct SDL_Texture;
namespace hdr_scope_job {
struct NativeHdrWaveformResult;
}

// Main-thread presentation for completed HDR waveform bitmaps.
class HdrWaveformPresentation {
 public:
  HdrWaveformPresentation() = default;
  ~HdrWaveformPresentation();
  HdrWaveformPresentation(const HdrWaveformPresentation&) = delete;
  HdrWaveformPresentation& operator=(const HdrWaveformPresentation&) = delete;

  void apply(hdr_scope_job::NativeHdrWaveformResult&& result);
  void clear_preview();
  void set_updating(bool updating);
  void set_visible(bool visible);
  void request_repaint() { needs_repaint_ = true; }
  bool needs_repaint() const { return needs_repaint_; }
  std::string title() const;
  SDL_Texture* texture_for_present(SDL_Renderer* renderer);

 private:
  SDL_Texture* texture_{nullptr};
  int texture_width_{0};
  int texture_height_{0};
  bool valid_texture_{false};
  std::vector<uint8_t> pending_rgb_;
  int pending_width_{0};
  int pending_height_{0};
  std::string title_suffix_;
  bool updating_{false};
  bool visible_{false};
  bool needs_repaint_{true};
};
