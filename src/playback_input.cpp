#include "playback_input.h"

#ifdef _WIN32
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <imm.h>
#endif

void configure_playback_input(SDL_Window* window) {
#ifdef _WIN32
  // The playback window handles shortcuts, not text composition. SDL2 starts
  // text input by default and Windows can reattach the IME on focus changes.
  if (SDL_GetKeyboardFocus() == window) {
    SDL_StopTextInput();
  }

  SDL_SysWMinfo info{};
  SDL_VERSION(&info.version);
  if (SDL_GetWindowWMInfo(window, &info) && info.subsystem == SDL_SYSWM_WINDOWS) {
    ImmAssociateContext(info.info.win.window, nullptr);
  }
#else
  (void)window;
#endif
}
