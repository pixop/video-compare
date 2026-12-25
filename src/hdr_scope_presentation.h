#pragma once

#include "hdr_scope_waveform_result.h"
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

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
  void set_updating(bool updating);
  void set_visible(bool visible);
  void request_repaint() { needs_repaint_ = true; }
  bool needs_repaint() const { return needs_repaint_; }
  bool has_preview() const { return valid_; }
  std::string title() const;
  void present(SDL_Renderer* renderer, int drawable_w, int drawable_h);

 protected:
  explicit Presentation(const char* name) : name_(name) {}
  void set_preview(bool valid, std::string suffix);

 private:
  virtual void draw(Canvas& canvas) = 0;
  const char* name_;
  std::string suffix_;
  Canvas canvas_;
  bool valid_{false};
  bool updating_{false};
  bool visible_{false};
  bool needs_repaint_{true};
};

template <typename Result>
class Preview : public Presentation {
 public:
  using Presentation::Presentation;
  void apply(Result&& result) {
    if (result.ok) {
      result_ = std::move(result);
      set_preview(true, std::move(result_.title_suffix));
    }
  }
  void clear_preview() override {
    result_ = {};
    set_preview(false, {});
  }

 protected:
  Result result_{};
};

}  // namespace hdr_scope
