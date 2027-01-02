#pragma once
#include <SDL3/SDL.h>
#include "hdr_color.h"

namespace overlay {
constexpr float kDefaultHdrTextBoost = 2.0F;
constexpr Uint8 kBackgroundAlpha = 100;
constexpr Uint8 kPanelAlpha = 150;
constexpr Uint8 kEmphasisAlpha = 200;
constexpr Uint8 kHdrBackgroundAlpha = 225;

struct Colors {
  SDL_Color text;
  SDL_Color background;
  SDL_Color panel;
  SDL_Color emphasis;

  // SDL converts sRGB textures to linear RGB before scaling. Keeping this
  // separate from the bytes lets even white glyphs exceed SDR white.
  float text_scale;
  Uint8 text_mod{255};

  bool draw_text(SDL_Renderer* renderer, SDL_Texture* texture, const SDL_FRect* src, const SDL_FRect* dst) const {
    if (text_mod != 255) {
      if (!SDL_SetTextureColorMod(texture, text_mod, text_mod, text_mod)) {
        return false;
      }

      const bool drawn = SDL_RenderTexture(renderer, texture, src, dst);

      return SDL_SetTextureColorMod(texture, 255, 255, 255) && drawn;
    }

    if (text_scale == 1.0F) {
      return SDL_RenderTexture(renderer, texture, src, dst);
    }

    float previous;

    if (!SDL_GetRenderColorScale(renderer, &previous) || !SDL_SetRenderColorScale(renderer, text_scale)) {
      return false;
    }

    const bool drawn = SDL_RenderTexture(renderer, texture, src, dst);

    return SDL_SetRenderColorScale(renderer, previous) && drawn;
  }
};

constexpr SDL_Color background_color(bool hdr, SDL_Color background) {
  if (hdr) {
    // Let only about 4% of HDR highlights through the HUD.
    background.a = kHdrBackgroundAlpha;
  }

  return background;
}

constexpr Colors colors(bool hdr, float boost = kDefaultHdrTextBoost, SDL_Color text = {255, 255, 255, 255}, SDL_Color background = {0, 0, 0, kBackgroundAlpha}) {
  SDL_Color panel = background;
  SDL_Color emphasis = background;

  panel.a = kPanelAlpha;
  emphasis.a = kEmphasisAlpha;

  return {text, background_color(hdr, background), background_color(hdr, panel), background_color(hdr, emphasis), hdr ? boost : 1.0F};
}

inline Colors preview_colors(float boost) {
  // Compress glyphs with the same curve as 100-nit white at zero EV.
  // Keep the dark HDR backplates and leave opacity and video exposure independent.
  auto result = colors(true, 1.0F);
  result.text_mod = static_cast<Uint8>(255.0F * hdr_color::linear_to_srgb(boost / (1.0F + boost)) + 0.5F);

  return result;
}
}  // namespace overlay
