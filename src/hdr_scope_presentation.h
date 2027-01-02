#pragma once

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "hdr_scope_waveform_result.h"

namespace hdr_scope {

constexpr SDL_Color kText{232, 232, 232, 255};
constexpr SDL_Color kMuted{169, 180, 193, 255};
constexpr SDL_Color kBlue{140, 184, 235, 255};
constexpr SDL_Color kGold{255, 220, 110, 255};
constexpr SDL_Color kWarning{255, 115, 80, 255};
constexpr SDL_Color kGrid{38, 38, 38, 255};
constexpr SDL_Color kReference{64, 64, 64, 255};

struct TextureDeleter {
  void operator()(SDL_Texture* texture) const { SDL_DestroyTexture(texture); }
};
using Texture = std::unique_ptr<SDL_Texture, TextureDeleter>;

struct Readout {
  std::string text;
  std::string compact;
  SDL_Color color;
  bool warning{false};
};

// One cache per window. Coordinates are physical output pixels, including on Retina.
class Canvas {
 public:
  void prepare(SDL_Renderer* renderer, int width, int height);
  int width(const std::string& text);
  void text(const std::string& label, int x, int center_y, SDL_Color color = kText);
  void fill(int x, int y, int w, int h, SDL_Color color);
  void header(int side, const std::string& source, const std::string& detail, const Readout& reading, const std::string& short_detail = {});
  void legend(const hdr_scope_job::ChannelLayout& layout, int center_x, int center_y, int first = 0, int end = 3);
  void centered(int side, const std::string& message, SDL_Color color = kMuted);

  SDL_Renderer* renderer{nullptr};
  int font_size{0};
  int pad{0};
  int pane_w{0};
  int height{0};
  int header_h{0};

 private:
  SDL_Texture* label(const std::string& text);
  std::unique_ptr<TTF_Font, decltype(&TTF_CloseFont)> font_{nullptr, TTF_CloseFont};
  std::unordered_map<std::string, Texture> labels_;
};

// Batch intersections by channel mask so an overlay needs at most seven colors.
class OverlayRects {
 public:
  void add(unsigned mask, SDL_FRect rect) { groups_[mask].push_back(rect); }

  void draw(Canvas& canvas, const hdr_scope_job::ChannelLayout& layout, float intensity = 1.0F);

 private:
  std::array<std::vector<SDL_FRect>, 8> groups_;
};

struct SignalTick {
  float position;
  const char* label;
};
const std::array<SignalTick, 5>& signal_ticks(bool chroma);
const char* transfer_label(AVColorTransferCharacteristic trc, ScopeColorMode mode);
std::string channel_label(const hdr_scope_job::ChannelLayout& layout, bool compact = false);
SDL_Color channel_color(const hdr_scope_job::ChannelLayout& layout, int plot);

struct NitsTick {
  float nits;
  std::string label;
};
std::vector<NitsTick> nits_ticks(int max_nits);
std::string format_nits(int nits);

// Reserve space for endpoint and reference labels before adding intermediate ticks.
class TickSpace {
 public:
  bool reserve(int start, int size, int gap);

 private:
  std::vector<std::pair<int, int>> used_;
};

class Presentation {
 public:
  virtual ~Presentation() = default;
  virtual void clear_preview() = 0;
  void set_visible(bool visible);

  void request_repaint() { needs_repaint_ = true; }

  bool needs_repaint() const { return needs_repaint_; }

  bool has_preview() const { return valid_; }

  void present(SDL_Renderer* renderer, int drawable_w, int drawable_h);

 protected:
  void set_preview(bool valid);

 private:
  virtual void draw(Canvas& canvas) = 0;
  Canvas canvas_;
  Texture back_buffer_;
  bool valid_{false};
  bool visible_{false};
  bool needs_repaint_{true};
};

template <typename Result>
class Preview : public Presentation {
 public:
  void apply(Result&& result) {
    if (result.ok) {
      result_ = std::move(result);
      set_preview(true);
    }
  }

  void clear_preview() override {
    result_ = {};
    set_preview(false);
  }

 protected:
  Result result_{};
};

}  // namespace hdr_scope
