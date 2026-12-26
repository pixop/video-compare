#define SDL_MAIN_HANDLED
#include "display.h"
#include "frame_metadata.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <stdexcept>

namespace {

void check(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void key(Display& display, SDL_Keycode keycode, SDL_Keymod mod = SDL_KMOD_NONE) {
  SDL_Event event{};
  event.type = SDL_EVENT_KEY_DOWN;
  event.key.key = keycode;
  event.key.mod = mod;
  display.handle_event(event);
}

std::string display_state(Display& display) {
  std::ostringstream capture;
  auto* previous = std::cout.rdbuf(capture.rdbuf());
  key(display, SDLK_X, SDL_KMOD_SHIFT);
  std::cout.rdbuf(previous);
  return capture.str();
}

struct Capture {
  std::string left, right, osd;

  Capture(const std::string& l, const std::string& r, int index) {
    const auto suffix = "_000" + std::to_string(index) + ".png";
    left = l + suffix;
    right = r + suffix;
    osd = l + "_" + r + "_osd" + suffix;
  }
  ~Capture() {
    std::remove(left.c_str());
    std::remove(right.c_str());
    std::remove(osd.c_str());
  }
};

std::string read_png(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  std::string bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  check(bytes.size() > 33 && bytes.substr(1, 3) == "PNG", "missing PNG");
  return bytes;
}

void exercise_preview(hdr_output::Mode mode) {
  SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
  SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_OVERRIDE);
  const std::string l = "preview-pq-" + std::to_string(std::random_device{}());
  const std::string r = "preview-hlg-" + std::to_string(std::random_device{}());
  constexpr int width = 320, height = 180;
  const hdr_color::ReferenceLevels first{100, hdr_color::HlgReference(600)};
  const hdr_color::ReferenceLevels second{203, hdr_color::HlgReference(1000)};
  const hdr_output::Inputs inputs{{1.5F, first}, {{2, first}, {0.75F, second}}};
  Display display(0, Display::Mode::Split, false, false, false, 1, {}, Display::AspectLockMode::Off, Display::AspectViewMode::Stretch, true, true, false, false, ConversionFit::Stretch,
                  {width, height}, width, height, 1, 1, false, false, l + ".mkv", r + ".mkv", inputs, 2, {mode, -0.5F});
  if (mode == hdr_output::Mode::Auto) {
    // The same SDR-only backend must fail when the user explicitly requires HDR.
    const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(SDL_CreateWindow("Strict HDR", 64, 64, SDL_WINDOW_HIDDEN), SDL_DestroyWindow);
    check(window != nullptr, "strict output test window");
    hdr_output::NativeHdrStatus status;
    bool rejected = false;
    try {
      SDL_DestroyRenderer(hdr_output::create_renderer(window.get(), hdr_output::Mode::Native, status));
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    check(rejected, "strict HDR output accepted the SDR renderer");
  }
  const auto release = [](AVFrame* frame) { av_frame_free(&frame); };
  std::unique_ptr<AVFrame, decltype(release)> left(av_frame_alloc(), release), right(av_frame_alloc(), release);
  for (auto* f : {left.get(), right.get()}) {
    check(f != nullptr, "frame allocation");
    f->format = AV_PIX_FMT_RGB48LE;
    f->width = width;
    f->height = height;
    f->color_range = AVCOL_RANGE_JPEG;
    f->color_primaries = AVCOL_PRI_BT2020;
    f->color_trc = f == left.get() ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
    check(av_frame_get_buffer(f, 32) == 0, "frame buffer allocation");
    for (int y = 0; y < height; ++y) {
      std::fill_n(reinterpret_cast<uint16_t*>(f->data[0] + y * f->linesize[0]), width * 3, 32768);
    }
    FrameMetadata::set_key(f, "paused");
  }

  SDL_Event move{};
  move.type = SDL_EVENT_MOUSE_MOTION;
  move.motion.x = width / 2;
  move.motion.y = height / 2;
  display.handle_event(move);
  key(display, SDLK_SPACE);
  key(display, SDLK_3);
  check(display_state(display).find("hdr_output=sdr exposure=-0.5EV gain_left=1.5 gain_right=2 sdr_white=100 hlg_peak=600 hlg_gamma=1.10682") != std::string::npos, "preview display state");
  const auto save = [&] {
    key(display, SDLK_F);
    check(display.possibly_refresh(left.get(), right.get(), "1/1", 40000), "paused refresh");
  };
  Capture before(l, r, 1), brighter(l, r, 2), restored(l, r, 3);
  save();
  key(display, SDLK_N);
  check(display_state(display).find("exposure=0EV") != std::string::npos, "display state must use the live exposure");
  save();
  key(display, SDLK_B);
  save();
  check(!display.get_play(), "exposure unpaused playback");
  check(read_png(before.left) == read_png(brighter.left) && read_png(before.right) == read_png(brighter.right), "exposure affected source exports");
  const auto osd = read_png(before.osd);
  check(osd != read_png(brighter.osd) && osd == read_png(restored.osd), "exposure did not invalidate or restore the paused split");
  int index = 4;
  for (auto k : {SDLK_LEFTBRACKET, SDLK_RIGHTBRACKET, SDLK_N}) {
    Capture unchanged(l, r, index++);
    key(display, k, k == SDLK_N ? SDL_KMOD_SHIFT : SDL_KMOD_NONE);
    save();
    check(osd == read_png(unchanged.osd), "brackets and Shift+N must leave exposure unchanged");
  }
  check(osd.find("sRGB") != std::string::npos || osd.find("cICP\x01\x0d") != std::string::npos, "expected sRGB preview screenshot");
  display.set_num_right_videos(2);
  key(display, SDLK_S);
  check(display_state(display).find("swapped=true right=1 hdr_output=sdr exposure=-0.5EV gain_left=1.5 gain_right=2 ") != std::string::npos, "swap keeps input gains");
  key(display, SDLK_TAB);
  check(display_state(display).find("swapped=true right=2 hdr_output=sdr exposure=-0.5EV gain_left=1.5 gain_right=0.75 sdr_white=100:203 hlg_peak=600:1000 hlg_gamma=1.10682:1.2") != std::string::npos,
        "Tab selects the active right input in file order");
  auto levels = display.displayed_hdr_levels();
  check(levels.left.sdr_white_nits == 203 && levels.right.sdr_white_nits == 100 && levels.left.hlg.peak_nits() == 1000 && levels.right.hlg.peak_nits() == 600, "swapped reference levels");
  key(display, SDLK_S);
  levels = display.displayed_hdr_levels();
  check(levels.left.sdr_white_nits == 100 && levels.right.sdr_white_nits == 203 && levels.left.hlg.peak_nits() == 600 && levels.right.hlg.peak_nits() == 1000, "restored reference levels");
}

}  // namespace

int main() {
  try {
    using hdr_output::Mode;
    hdr_output::NativeHdrStatus status;
    status.output_hdr_capable = true;
    check(!status.use_native_texture(Mode::Auto) && status.use_native_texture(Mode::Native), "HDR loss must switch only automatic output");
    status.display_hdr_enabled = true;
    check(status.use_native_texture(Mode::Auto) && !status.use_native_texture(Mode::Sdr), "HDR return must respect forced SDR output");
    const auto normal = overlay::preview_colors(1), boosted = overlay::preview_colors(2);
    check(normal.text_mod < boosted.text_mod && boosted.text_mod < 255, "preview text boost must retain highlight headroom");
    exercise_preview(Mode::Auto);
    exercise_preview(Mode::Sdr);
    std::puts("test_hdr_preview_display: OK");
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
}
