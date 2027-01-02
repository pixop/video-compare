#define SDL_MAIN_HANDLED
#include "keyframe_index.h"
#include "keyframe_index_probe.h"
#include "playback_keyframe.h"
#include "string_utils.h"
#include "video_compare.h"
extern "C" {
#include <libavformat/avformat.h>
}
#include <SDL3/SDL.h>
#include <limits.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#ifdef _WIN32
#include <direct.h>
#include <stdlib.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#include <thread>
#include <vector>

#ifdef TEST_WRAP_SEEK
namespace {
Uint32 first_sdl_window_id();
}

// Capture the speed label actually sent to SDL_ttf, including after Tab.
static std::atomic<int> seek_calls{0};
static bool saw_seek_warning = false;
static bool saw_capture_hint = false;
static bool saw_mos_comparison = false;

// Read the actual right-hand image immediately before SDL presents the HStack.
static bool capture_pictures = false;
static std::vector<int> pictures;

// Optional timing for the qualification harness on the SDL dummy renderer.
static std::atomic<bool> time_presentations{false};
static std::vector<Uint64> presentations;
extern "C" bool __real_SDL_RenderPresent(SDL_Renderer*);
extern "C" bool __wrap_SDL_RenderPresent(SDL_Renderer* renderer) {
  if (capture_pictures) {
    SDL_Rect row{320, 90, 320, 1};
    SDL_Surface* pixels = SDL_RenderReadPixels(renderer, &row);
    int number = 0;

    if (!pixels) {
      number = -1;
    } else {
      for (int bit = 0; bit < 8; ++bit) {
        Uint8 red = 0;

        if (!SDL_ReadSurfacePixel(pixels, bit * 40 + 20, 0, &red, nullptr, nullptr, nullptr)) {
          number = -1;
          break;
        }

        if (red > 128) {
          number |= 1 << bit;
        }
      }
    }

    SDL_DestroySurface(pixels);

    if (pictures.empty() || pictures.back() != number) {
      pictures.push_back(number);
    }
  }

  if (time_presentations.load()) {
    presentations.push_back(SDL_GetTicksNS());
  }

  return __real_SDL_RenderPresent(renderer);
}

// Simulate stalls on catch-up iterations too, independent of CPU speed.
static bool slow_fps_test = false;
static std::string first_fps_label;
extern "C" bool __real_SDL_PollEvent(SDL_Event*);
extern "C" bool __wrap_SDL_PollEvent(SDL_Event* event) {
  const bool result = __real_SDL_PollEvent(event);

  if (slow_fps_test && !result) {
    SDL_Delay(10);
  }

  return result;
}

static std::string hud_speed;
static double max_clock_error_30fps = 0.0;

static void observe_hud_text(const char* text, const SDL_Surface* surface) {
  if (std::strcmp(text, "Seeking requires seekable inputs") == 0) {
    int window_width = 0;
    saw_seek_warning = surface && SDL_GetWindowSizeInPixels(SDL_GetWindowFromID(first_sdl_window_id()), &window_width, nullptr) && surface->w <= window_width - 16;
  }

  if (first_fps_label.empty() && std::strncmp(text, "Video/UI FPS:", 13) == 0) {
    first_fps_label = text;
  }

  if (text[0] == '@') {
    hud_speed = text;
    max_clock_error_30fps = std::max(max_clock_error_30fps, std::fabs(std::atof(text + 1) - 30.0));
  }
}

extern "C" SDL_Surface* __real_TTF_RenderText_Blended(TTF_Font*, const char*, size_t, SDL_Color);
extern "C" SDL_Surface* __wrap_TTF_RenderText_Blended(TTF_Font* font, const char* text, size_t length, SDL_Color color) {
  auto* surface = __real_TTF_RenderText_Blended(font, text, length, color);
  observe_hud_text(text, surface);

  return surface;
}

extern "C" SDL_Surface* __real_TTF_RenderText_Blended_Wrapped(TTF_Font*, const char*, size_t, SDL_Color, int);
extern "C" SDL_Surface* __wrap_TTF_RenderText_Blended_Wrapped(TTF_Font* font, const char* text, size_t length, SDL_Color color, int width) {
  auto* surface = __real_TTF_RenderText_Blended_Wrapped(font, text, length, color, width);
  observe_hud_text(text, surface);

  const bool hint = std::strstr(text, "Space to play") && std::strstr(text, "Alt+M to cancel");
  const bool comparison = std::strstr(text, "Left  CVQA est. MOS ") && std::strstr(text, "Right  CVQA est. MOS ") && std::strstr(text, "  |  SimpleVQA ");

  if (surface && (hint || comparison)) {
    int window_width = 0, natural_width = 0, natural_height = 0;

    if (SDL_GetWindowSizeInPixels(SDL_GetWindowFromID(first_sdl_window_id()), &window_width, nullptr) && TTF_GetStringSizeWrapped(font, text, length, 0, &natural_width, &natural_height) && surface->w <= window_width - 16 &&
        (natural_width > window_width - 16 || surface->h == natural_height)) {
      if (hint) {
        saw_capture_hint = true;
      }

      if (comparison) {
        saw_mos_comparison = true;
      }
    }
  }

  return surface;
}

// Fail the first backward seek through its final byte fallback, or fail recovery too.
static std::atomic<bool> fail_seek{false};
static bool fail_restore = false;
extern "C" int __real_av_seek_frame(AVFormatContext*, int, int64_t, int);
extern "C" int __wrap_av_seek_frame(AVFormatContext* context, int stream, int64_t target, int flags) {
  ++seek_calls;

  if (fail_seek.load()) {
    if (!fail_restore && (flags & AVSEEK_FLAG_BYTE)) {
      fail_seek.store(false);
    }

    return AVERROR(EIO);
  }

  return __real_av_seek_frame(context, stream, target, flags);
}
#endif

namespace {

enum class Scenario {
  Baseline,
  FrameMetrics,
  HdrFrameMetrics,
  HdrSequenceMetrics,
  HdrVmaf,
  HdrPerceptual,
  MetricWindow,
  SimpleVqa,
  EventInjection,
  HighDpiInput,
  Seek,
  SeekSync,
  PipeSeek,
  ClipboardSeek,
  StillSeek,
  StartupStillSeek,
  SyncMismatch,
  SeekAutoFps,
  SeekPrecision,
  SeekShift,
  MultiRightSync,
  QuantizedSync,
  MixedRateKeyframes,
  ShiftAcrossTab,
  EmptyCrop,
  TimeShiftSync,
  SharedDecoderEof,
  UnequalDurationLoop,
  FrameNavigation,
  StartupForwardSeek,
  StartupKeyframe,
  KeyframeNavigation,
  KeyframeNavigationEof,
  KeyframeNavigationEofRecovery,
  KeyframeNavigationGop25,
  KeyframeNavigationAsymmetric,
  KeyframeNavigationUnionTimeShift,
  BufferForwardOnly,
  BufferPingPong,
  SeekBurstForward,
  SeekBurstMixed,
  CropCopy,
  VfrLoop,
#ifdef TEST_WRAP_SEEK
  PicturesFiltered,
  PicturesNative,
  PicturesDifference,
  Fps,
  FpsCatchup,
  FailedUndo,
  FailedRestore,
#endif
  InteractiveCrop,
  DynamicSwap
};

std::atomic<int> events_pushed{0};
std::atomic<bool> watchdog_fired{false};

struct IntegrationStdoutCapture {
  mutable std::mutex mutex;
  std::string data;

  class StreamBuf final : public std::streambuf {
   public:
    explicit StreamBuf(IntegrationStdoutCapture* owner) : owner_(owner) {}

   protected:
    int overflow(int character) override {
      if (character == EOF) {
        return EOF;
      }

      append_character(static_cast<char>(character));

      return character;
    }

    std::streamsize xsputn(const char* characters, std::streamsize count) override {
      if (count > 0) {
        std::lock_guard<std::mutex> lock(owner_->mutex);
        owner_->data.append(characters, static_cast<size_t>(count));
      }

      return count;
    }

   private:
    IntegrationStdoutCapture* owner_{nullptr};

    void append_character(const char character) {
      std::lock_guard<std::mutex> lock(owner_->mutex);
      owner_->data.push_back(character);
    }
  };

  StreamBuf stream_buf;

  IntegrationStdoutCapture() : stream_buf(this) {}

  std::string snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);

    return data;
  }
};

IntegrationStdoutCapture* g_integration_stdout_capture = nullptr;
std::vector<size_t>* g_official_display_dump_indices = nullptr;

struct CropCopyCheckpointFailure {
  std::atomic<bool> failed{false};
  std::mutex message_mutex;
  std::string message;
};

CropCopyCheckpointFailure g_crop_copy_checkpoint;

void reset_helper_counters() {
  events_pushed.store(0);
  watchdog_fired.store(false);
}

bool is_stress_scenario(const Scenario scenario) {
  return scenario == Scenario::SeekBurstForward || scenario == Scenario::SeekBurstMixed;
}

#ifdef TEST_WRAP_SEEK
bool captures_pictures(const Scenario scenario) {
  return scenario == Scenario::PicturesFiltered || scenario == Scenario::PicturesNative || scenario == Scenario::PicturesDifference;
}
#endif

const char* scenario_name(const Scenario scenario) {
  switch (scenario) {
    case Scenario::Baseline:
      return "baseline";
    case Scenario::FrameMetrics:
      return "frame-metrics";
    case Scenario::HdrFrameMetrics:
      return "hdr-frame-metrics";
    case Scenario::HdrSequenceMetrics:
      return "hdr-sequence-metrics";
    case Scenario::MetricWindow:
      return "metrics-window";
    case Scenario::HdrPerceptual:
      return "hdr-perceptual";
    case Scenario::HdrVmaf:
      return "hdr-vmaf";
    case Scenario::SimpleVqa:
      return "simplevqa";
    case Scenario::EventInjection:
      return "event-injection";
    case Scenario::HighDpiInput:
      return "high-dpi-input";
    case Scenario::Seek:
      return "seek";
    case Scenario::PipeSeek:
      return "pipe-seek";
    case Scenario::SeekSync:
      return "seek-sync";
    case Scenario::ClipboardSeek:
      return "clipboard-seek";
    case Scenario::StillSeek:
      return "still-seek";
    case Scenario::StartupStillSeek:
      return "startup-still-seek";
    case Scenario::SyncMismatch:
      return "sync-mismatch";
    case Scenario::SeekAutoFps:
      return "seek-auto-fps";
    case Scenario::SeekPrecision:
      return "seek-precision";
    case Scenario::SeekShift:
      return "seek-shift";
    case Scenario::MixedRateKeyframes:
      return "mixed-rate-keyframes";
    case Scenario::ShiftAcrossTab:
      return "shift-across-tab";
    case Scenario::EmptyCrop:
      return "empty-crop";
    case Scenario::QuantizedSync:
      return "quantized-sync";
    case Scenario::MultiRightSync:
      return "multi-right-sync";
    case Scenario::TimeShiftSync:
      return "time-shift-sync";
    case Scenario::SharedDecoderEof:
      return "shared-decoder-eof";
    case Scenario::UnequalDurationLoop:
      return "unequal-duration-loop";
    case Scenario::FrameNavigation:
      return "frame-navigation";
    case Scenario::StartupForwardSeek:
      return "startup-forward-seek";
    case Scenario::StartupKeyframe:
      return "startup-keyframe";
    case Scenario::KeyframeNavigation:
      return "keyframe-navigation";
    case Scenario::KeyframeNavigationEof:
      return "keyframe-navigation-eof";
    case Scenario::KeyframeNavigationEofRecovery:
      return "keyframe-navigation-eof-recovery";
    case Scenario::KeyframeNavigationGop25:
      return "keyframe-navigation-gop25";
    case Scenario::KeyframeNavigationAsymmetric:
      return "keyframe-navigation-asymmetric";
    case Scenario::KeyframeNavigationUnionTimeShift:
      return "keyframe-navigation-union-time-shift";
    case Scenario::BufferForwardOnly:
      return "buffer-forward-only";
    case Scenario::BufferPingPong:
      return "buffer-pingpong";
    case Scenario::SeekBurstForward:
      return "seek-burst-forward";
    case Scenario::SeekBurstMixed:
      return "seek-burst-mixed";
    case Scenario::CropCopy:
      return "crop-copy";
    case Scenario::VfrLoop:
      return "vfr-loop";
#ifdef TEST_WRAP_SEEK
    case Scenario::PicturesFiltered:
      return "pictures-filtered";
    case Scenario::PicturesNative:
      return "pictures-native";
    case Scenario::PicturesDifference:
      return "pictures-difference";
    case Scenario::Fps:
      return "fps";
    case Scenario::FpsCatchup:
      return "fps-catchup";
    case Scenario::FailedUndo:
      return "failed-undo";
    case Scenario::FailedRestore:
      return "failed-restore";
#endif
    case Scenario::InteractiveCrop:
      return "interactive-crop";
    case Scenario::DynamicSwap:
      return "dynamic-swap";
  }

  return "unknown";
}

const char* stress_iteration_label() {
  const char* value = std::getenv("STRESS_ITERATION");

  return (value != nullptr && value[0] != '\0') ? value : "?";
}

bool vmaf_uhd() {
  const char* value = std::getenv("PIXVQA_TEST_VMAF_UHD");
  return value && *value;
}

// The release suite compares M, Ctrl+M and Alt+M on a known timeline.
int metric_window_size() {
  const char* text = std::getenv("PIXVQA_TEST_BUFFER");
  const int count = text ? std::stoi(text) : 50;

  if (count < 2 || count > 300) {
    throw std::runtime_error("Invalid qualification buffer size");
  }

  return count;
}

int watchdog_ticks_for(const Scenario scenario) {
  if (scenario == Scenario::MetricWindow) {
    return 12000;
  }
  if (scenario == Scenario::HdrSequenceMetrics) {
    return std::getenv("PIXVQA_TEST_CVQA") ? 1550 : 160;
  }
  if (scenario == Scenario::SimpleVqa || scenario == Scenario::HdrPerceptual) {
    return 2100;
  }
  if (scenario == Scenario::HdrVmaf) {
    return std::getenv("PIXVQA_TEST_CVQA") ? 1900 : 600;
  }
  if (scenario == Scenario::HdrFrameMetrics && std::getenv("PIXVQA_TEST_CVQA")) {
    return 1250;
  }

  // 100 ms per tick. Stress seeks serialize on drain/restart; 12 s is too tight.
  // crop-copy walks several crop/copy/undo/Shift+X rounds after the shared settle.
  if (scenario == Scenario::CropCopy) {
    return 400;
  }
  if (scenario == Scenario::InteractiveCrop || scenario == Scenario::SeekSync) {
    return 250;
  }

  if (scenario == Scenario::KeyframeNavigationUnionTimeShift) {
    const char* steps_env = std::getenv("KEYFRAME_NAV_STEPS");
    const char* warmup_env = std::getenv("KEYFRAME_NAV_WARMUP_D");
    const int steps = (steps_env != nullptr && steps_env[0] != '\0') ? std::max(1, std::atoi(steps_env)) : 3;
    const int warmup = (warmup_env != nullptr && warmup_env[0] != '\0') ? std::max(0, std::atoi(warmup_env)) : 0;

    return 120 + (warmup + steps + 1) * 28;
  }

  return is_stress_scenario(scenario) ? 250 : 120;
}

void sleep_ms(const int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

struct SyncPlaybackTiming {
  using Clock = std::chrono::steady_clock;
  Clock::time_point started;
  Clock::time_point pause_requested;

  static bool applies_to(Scenario scenario) { return scenario == Scenario::MultiRightSync || scenario == Scenario::QuantizedSync; }

  bool check(double pts) const {
    // The event thread can wake late on a busy runner. Keep the existing
    // allowances for startup lag and playback lead relative to elapsed time.
    const double elapsed = std::chrono::duration<double>(pause_requested - started).count();

    if (pts < elapsed - 0.50 || pts > elapsed + 0.35) {
      std::fprintf(stderr, "FAIL sync playback PTS %.3f after %.3f s (expected %.3f to %.3f)\n", pts, elapsed, elapsed - 0.50, elapsed + 0.35);
      return false;
    }

    std::printf("Sync playback PTS %.3f after %.3f s\n", pts, elapsed);
    return true;
  }
};

void require_readable_file(const char* path) {
  FILE* file = std::fopen(path, "rb");
  if (file == nullptr) {
    throw std::runtime_error(std::string("fixture is not readable: ") + path);
  }

  std::fclose(file);
}

void prepare_dummy_software_sdl() {
  SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
  SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_OVERRIDE);
}

Uint32 first_sdl_window_id() {
  for (Uint32 id = 1; id < 32; ++id) {
    if (SDL_GetWindowFromID(id) != nullptr) {
      return id;
    }
  }

  return 0;
}

void push_quit() {
  // A playback exception can unwind Display and shut down SDL before the helper exits.
  if (!SDL_WasInit(SDL_INIT_EVENTS)) {
    return;
  }

  SDL_Event event{};
  event.type = SDL_EVENT_QUIT;

  if (!SDL_PushEvent(&event)) {
    std::fprintf(stderr, "SDL_PushEvent(SDL_QUIT) failed: %s\n", SDL_GetError());
  } else {
    events_pushed.fetch_add(1);
  }
}

void push_keydown(const SDL_Keycode key, const SDL_Scancode scancode, const Uint32 window_id, const SDL_Keymod mod = SDL_KMOD_NONE) {
  SDL_Event event{};
  event.type = SDL_EVENT_KEY_DOWN;
  event.key.timestamp = SDL_GetTicksNS();
  event.key.windowID = window_id;
  event.key.down = true;
  event.key.repeat = false;
  event.key.scancode = scancode;
  event.key.key = key;
  event.key.mod = mod;

  if (!SDL_PushEvent(&event)) {
    std::fprintf(stderr, "SDL_PushEvent(KEYDOWN) failed: %s\n", SDL_GetError());
  } else {
    events_pushed.fetch_add(1);
  }
}

SDL_Keymod clipboard_mod() {
#ifdef __APPLE__
  return static_cast<SDL_Keymod>(SDL_KMOD_GUI);
#else
  return static_cast<SDL_Keymod>(SDL_KMOD_CTRL);
#endif
}

void push_copy_timestamp() {
  push_keydown(SDLK_C, SDL_SCANCODE_C, 0, clipboard_mod());
}

void push_seek_click(int x) {
  SDL_Event click{};
  click.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  click.button.button = SDL_BUTTON_LEFT;
  click.button.x = x;

  SDL_PushEvent(&click);
}

void push_crop_gesture(const SDL_Keycode side_key, const SDL_Scancode side_scancode, const int x0, const int y0, const int x1, const int y1) {
  SDL_Event events[5]{};

  const Uint64 timestamp = SDL_GetTicksNS();

  events[0].type = SDL_EVENT_KEY_DOWN;
  events[0].key.timestamp = timestamp;
  events[0].key.windowID = 0;
  events[0].key.down = true;
  events[0].key.repeat = false;
  events[0].key.scancode = side_scancode;
  events[0].key.key = side_key;
  events[0].key.mod = SDL_KMOD_SHIFT;

  events[1].type = SDL_EVENT_MOUSE_MOTION;
  events[1].motion.timestamp = timestamp;
  events[1].motion.windowID = 0;
  events[1].motion.x = static_cast<float>(x0);
  events[1].motion.y = static_cast<float>(y0);

  events[2].type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  events[2].button.timestamp = timestamp;
  events[2].button.windowID = 0;
  events[2].button.button = SDL_BUTTON_LEFT;
  events[2].button.down = true;
  events[2].button.clicks = 1;
  events[2].button.x = static_cast<float>(x0);
  events[2].button.y = static_cast<float>(y0);

  events[3].type = SDL_EVENT_MOUSE_MOTION;
  events[3].motion.timestamp = timestamp;
  events[3].motion.windowID = 0;
  events[3].motion.x = static_cast<float>(x1);
  events[3].motion.y = static_cast<float>(y1);

  events[4].type = SDL_EVENT_MOUSE_BUTTON_UP;
  events[4].button.timestamp = timestamp;
  events[4].button.windowID = 0;
  events[4].button.button = SDL_BUTTON_LEFT;
  events[4].button.down = false;
  events[4].button.clicks = 1;
  events[4].button.x = static_cast<float>(x1);
  events[4].button.y = static_cast<float>(y1);

  constexpr int kEventCount = sizeof(events) / sizeof(events[0]);
  const int added = SDL_PeepEvents(events, kEventCount, SDL_ADDEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST);
  if (added < 0) {
    std::fprintf(stderr, "SDL_PeepEvents(crop gesture) failed: %s\n", SDL_GetError());
    return;
  }

  events_pushed.fetch_add(added);

  if (added != kEventCount) {
    std::fprintf(stderr, "SDL_PeepEvents(crop gesture) added %d/%d events\n", added, kEventCount);
  }
}

void wait_for_filter_refresh() {
  // Crop/copy/clear/undo force a same-position seek and filter rebuild. Shift+X
  // reads Display metadata, which updates only after the new frames refresh.
  sleep_ms(700);
}

size_t count_display_state_messages(const std::string& output) {
  size_t count = 0;
  size_t pos = 0;
  const std::string needle = "Display state:";

  while ((pos = output.find(needle, pos)) != std::string::npos) {
    ++count;
    pos += needle.size();
  }

  return count;
}

constexpr size_t kInvalidDisplayDumpIndex = static_cast<size_t>(-1);

size_t display_state_count_locked() {
  if (g_integration_stdout_capture == nullptr) {
    return 0;
  }

  std::lock_guard<std::mutex> lock(g_integration_stdout_capture->mutex);

  return count_display_state_messages(g_integration_stdout_capture->data);
}

// Emit Shift+X and return the 0-based index of a newly appended Display state line.
bool emit_shift_x_and_wait_for_new_display_state(size_t* new_line_index, const int response_wait_ms) {
  const size_t before_count = display_state_count_locked();

  push_keydown(SDLK_X, SDL_SCANCODE_X, 0, SDL_KMOD_SHIFT);

  constexpr int kPollStepMs = 25;

  for (int waited = 0; waited < response_wait_ms; waited += kPollStepMs) {
    sleep_ms(kPollStepMs);

    const size_t after_count = display_state_count_locked();

    if (after_count > before_count) {
      *new_line_index = before_count;
      return true;
    }
  }

  return false;
}

void dump_display_filters() {
  if (g_official_display_dump_indices == nullptr) {
    push_keydown(SDLK_X, SDL_SCANCODE_X, 0, SDL_KMOD_SHIFT);
    sleep_ms(200);
    return;
  }

  size_t new_line_index = 0;
  constexpr int kOfficialDumpResponseWaitMs = 2500;

  if (emit_shift_x_and_wait_for_new_display_state(&new_line_index, kOfficialDumpResponseWaitMs)) {
    g_official_display_dump_indices->push_back(new_line_index);
  } else {
    g_official_display_dump_indices->push_back(kInvalidDisplayDumpIndex);
  }
}

void select_right_video(const int index) {
  push_keydown(static_cast<SDL_Keycode>(SDLK_1 + index), static_cast<SDL_Scancode>(SDL_SCANCODE_1 + index), 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
  sleep_ms(300);
}

void toggle_swap() {
  push_keydown(SDLK_S, SDL_SCANCODE_S, 0);
  sleep_ms(200);
}

void interactive_crop(const SDL_Keycode side_key, const SDL_Scancode side_scancode, const int x0, const int y0, const int x1, const int y1) {
  // Queue crop-mode entry and the complete drag as one transaction. This keeps
  // the synthetic gesture contiguous even if the platform pumps native mouse
  // events between main-loop iterations.
  push_crop_gesture(side_key, side_scancode, x0, y0, x1, y1);
  wait_for_filter_refresh();
}

void copy_visual_left_crop_to_others() {
  // Ctrl+Shift+L: visual-left crop -> right-side video(s). After Swap that is only the visual right.
  push_keydown(SDLK_L, SDL_SCANCODE_L, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
  wait_for_filter_refresh();
}

void copy_visual_right_crop_to_left() {
  push_keydown(SDLK_R, SDL_SCANCODE_R, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
  wait_for_filter_refresh();
}

void clear_visual_left_crop() {
  // Ctrl+L: clear the video currently displayed on the left.
  push_keydown(SDLK_L, SDL_SCANCODE_L, 0, SDL_KMOD_CTRL);
  wait_for_filter_refresh();
}

void clear_visual_right_crop() {
  // Ctrl+R: clear the video currently displayed on the right.
  push_keydown(SDLK_R, SDL_SCANCODE_R, 0, SDL_KMOD_CTRL);
  wait_for_filter_refresh();
}

void undo_last_crop() {
  push_keydown(SDLK_BACKSPACE, SDL_SCANCODE_BACKSPACE, 0);
  wait_for_filter_refresh();
}

std::string extract_quoted_field(const std::string& line, const std::string& key) {
  const std::string prefix = key + "=\"";
  const size_t start = line.find(prefix);
  if (start == std::string::npos) {
    return std::string();
  }

  std::string value;

  for (size_t i = start + prefix.size(); i < line.size(); ++i) {
    if (line[i] == '\\' && i + 1 < line.size()) {
      value.push_back(line[i + 1]);
      ++i;
      continue;
    }

    if (line[i] == '"') {
      break;
    }

    value.push_back(line[i]);
  }

  return value;
}

std::string extract_unquoted_field(const std::string& line, const std::string& key) {
  const std::string token = " " + key + "=";
  const size_t start = line.find(token);
  if (start == std::string::npos) {
    return std::string();
  }

  const size_t value_start = start + token.size();
  const size_t value_end = line.find(' ', value_start);

  return line.substr(value_start, value_end == std::string::npos ? std::string::npos : value_end - value_start);
}

struct FilterDump {
  std::string left;
  std::string right;
  std::string swapped;
  std::string right_id;

  std::string visual_left;
  std::string visual_right;

  std::string aspect;
  std::string window;
  std::string content;
  std::string ref_dar;
};

std::vector<FilterDump> parse_display_filters(const std::string& output) {
  std::vector<FilterDump> dumps;
  std::istringstream in(output);
  std::string line;

  while (std::getline(in, line)) {
    if (line.find("Display state:") == std::string::npos) {
      continue;
    }

    FilterDump dump;
    dump.left = extract_quoted_field(line, "filters_left");
    dump.right = extract_quoted_field(line, "filters_right");
    dump.swapped = extract_unquoted_field(line, "swapped");
    dump.right_id = extract_unquoted_field(line, "right");

    dump.visual_left = extract_unquoted_field(line, "visual_left");
    dump.visual_right = extract_unquoted_field(line, "visual_right");

    dump.aspect = extract_unquoted_field(line, "aspect");
    dump.window = extract_unquoted_field(line, "window");
    dump.content = extract_unquoted_field(line, "content");
    dump.ref_dar = extract_unquoted_field(line, "ref_dar");

    dumps.push_back(dump);
  }

  return dumps;
}

CropState crop_state_from_token(const std::string& token) {
  CropState state;

  int width = 0;
  int height = 0;
  int x = 0;
  int y = 0;

  if (std::sscanf(token.c_str(), "crop=%d:%d:%d:%d", &width, &height, &x, &y) == 4) {
    state.enabled = true;
    state.rect = {x, y, width, height};
  }

  return state;
}

std::string mapped_crop_token(const std::string& source_token, const int source_w, const int source_h, const int dest_w, const int dest_h) {
  const CropState mapped = video_filter_state::map_crop_state(crop_state_from_token(source_token), source_w, source_h, dest_w, dest_h);

  return mapped.enabled ? video_filter_state::crop_filter(mapped.rect) : std::string();
}

struct WindowSize {
  int w{0};
  int h{0};
};

struct ContentViewport {
  int x{0};
  int y{0};
  int w{0};
  int h{0};
};

bool same_viewport(const ContentViewport& a, const ContentViewport& b) {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

bool parse_window_size(const std::string& text, WindowSize* size) {
  return std::sscanf(text.c_str(), "%dx%d", &size->w, &size->h) == 2 && size->w > 0 && size->h > 0;
}

bool parse_content_viewport(const std::string& text, ContentViewport* viewport) {
  return std::sscanf(text.c_str(), "%d,%d,%dx%d", &viewport->x, &viewport->y, &viewport->w, &viewport->h) == 4 && viewport->w > 0 && viewport->h > 0;
}

bool parse_dar(const std::string& text, int* num, int* den) {
  return std::sscanf(text.c_str(), "%d:%d", num, den) == 2 && *num > 0 && *den > 0;
}

bool dar_equals(const int num, const int den, const int want_num, const int want_den) {
  return den != 0 && want_den != 0 && num * want_den == den * want_num;
}

// Same rounding as Display::update_content_window_layout() for one frame aspect.
ContentViewport viewport_for_aspect(const WindowSize& window, const float content_aspect) {
  ContentViewport viewport;

  const float window_aspect = static_cast<float>(window.w) / static_cast<float>(window.h);

  if (window_aspect > content_aspect) {
    viewport.h = window.h;

    const int rounded = static_cast<int>(std::round(static_cast<float>(viewport.h) * content_aspect));
    viewport.w = rounded < 1 ? 1 : rounded;
    viewport.x = (window.w - viewport.w) / 2;
  } else {
    viewport.w = window.w;

    const int rounded = static_cast<int>(std::round(static_cast<float>(viewport.w) / content_aspect));
    viewport.h = rounded < 1 ? 1 : rounded;
    viewport.y = (window.h - viewport.h) / 2;
  }

  return viewport;
}

std::string crop_token(const std::string& filters) {
  const size_t start = filters.find("crop=");
  if (start == std::string::npos) {
    return std::string();
  }

  size_t end = start;

  while (end < filters.size() && filters[end] != ',' && filters[end] != '"') {
    ++end;
  }

  return filters.substr(start, end - start);
}

void print_filter_dumps(const std::vector<FilterDump>& dumps) {
  for (size_t i = 0; i < dumps.size(); ++i) {
    std::printf(
        "crop-copy dump %zu: swapped=%s right=%s visual_left=%s visual_right=%s left=\"%s\" right_filters=\"%s\" crop_left=%s crop_right=%s\n",
        i,
        dumps[i].swapped.c_str(),
        dumps[i].right_id.c_str(),
        dumps[i].visual_left.c_str(),
        dumps[i].visual_right.c_str(),
        dumps[i].left.c_str(),
        dumps[i].right.c_str(),
        crop_token(dumps[i].left).c_str(),
        crop_token(dumps[i].right).empty() ? "(none)" : crop_token(dumps[i].right).c_str());
  }
}

bool crop_copy_checkpoint_display_state(const FilterDump& dump, const std::string& crop_a_token) {
  return dump.swapped == "false" && dump.right_id == "2" && crop_token(dump.left) == crop_a_token && crop_token(dump.right).empty();
}

bool wait_for_crop_copy_post_ctrl_r_clear_state() {
  if (g_integration_stdout_capture == nullptr || g_official_display_dump_indices == nullptr || g_official_display_dump_indices->empty()) {
    g_crop_copy_checkpoint.failed.store(true);

    std::lock_guard<std::mutex> lock(g_crop_copy_checkpoint.message_mutex);

    g_crop_copy_checkpoint.message = "undo+Ctrl+R checkpoint missing stdout capture or crop A reference dump";
    return false;
  }

  const std::string output = g_integration_stdout_capture->snapshot();
  const std::vector<FilterDump> all_dumps = parse_display_filters(output);
  const size_t crop_a_dump_index = g_official_display_dump_indices->front();

  if (crop_a_dump_index >= all_dumps.size()) {
    g_crop_copy_checkpoint.failed.store(true);

    std::lock_guard<std::mutex> lock(g_crop_copy_checkpoint.message_mutex);

    g_crop_copy_checkpoint.message = "undo+Ctrl+R checkpoint could not read crop A from official dump 0";
    return false;
  }

  const std::string crop_a_token = crop_token(all_dumps[crop_a_dump_index].left);

  if (crop_a_token.empty()) {
    g_crop_copy_checkpoint.failed.store(true);

    std::lock_guard<std::mutex> lock(g_crop_copy_checkpoint.message_mutex);

    g_crop_copy_checkpoint.message = "undo+Ctrl+R checkpoint crop A token missing from official dump 0";
    return false;
  }

  constexpr int kMaxProbes = 40;
  constexpr int kProbeResponseWaitMs = 400;

  FilterDump last_new_line_dump;
  bool saw_new_line = false;

  for (int probe = 0; probe < kMaxProbes; ++probe) {
    size_t new_line_index = 0;
    if (!emit_shift_x_and_wait_for_new_display_state(&new_line_index, kProbeResponseWaitMs)) {
      continue;
    }

    const std::vector<FilterDump> dumps = parse_display_filters(g_integration_stdout_capture->snapshot());
    if (new_line_index >= dumps.size()) {
      continue;
    }

    const FilterDump& probe_dump = dumps[new_line_index];
    last_new_line_dump = probe_dump;
    saw_new_line = true;

    if (crop_copy_checkpoint_display_state(probe_dump, crop_a_token)) {
      return true;
    }
  }

  std::ostringstream message;
  message << "timed out waiting for observable Shift+X state after undo+Ctrl+R (expected swapped=false right=2 left=" << crop_a_token << " right cleared)";

  if (saw_new_line) {
    message << "; last probe left crop=" << (crop_token(last_new_line_dump.left).empty() ? "(none)" : crop_token(last_new_line_dump.left))
            << " right crop=" << (crop_token(last_new_line_dump.right).empty() ? "(none)" : crop_token(last_new_line_dump.right)) << " swapped=" << last_new_line_dump.swapped << " right=" << last_new_line_dump.right_id;
  } else {
    message << "; Shift+X probes did not produce any new Display state lines";
  }

  g_crop_copy_checkpoint.failed.store(true);

  std::lock_guard<std::mutex> lock(g_crop_copy_checkpoint.message_mutex);

  g_crop_copy_checkpoint.message = message.str();
  return false;
}

bool parse_hhmmss(const std::string& text, double* seconds) {
  int hours = 0;
  int minutes = 0;
  int secs = 0;
  int millis = 0;

  if (std::sscanf(text.c_str(), "%d:%d:%d.%d", &hours, &minutes, &secs, &millis) != 4) {
    return false;
  }

  *seconds = static_cast<double>(hours * 3600 + minutes * 60 + secs) + static_cast<double>(millis) / 1000.0;
  return true;
}

bool file_is_non_empty(const char* path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

std::string resolve_path(const std::string& path) {
#if defined(_WIN32)
  char resolved[_MAX_PATH];
  if (::_fullpath(resolved, path.c_str(), sizeof(resolved)) == nullptr) {
    throw std::runtime_error("cannot resolve path: " + path);
  }
#else
  char resolved[PATH_MAX];
  if (::realpath(path.c_str(), resolved) == nullptr) {
    throw std::runtime_error("cannot resolve path: " + path);
  }
#endif

  return resolved;
}

// F writes PNGs into cwd. Isolate still-seek dumps so the repo root stays clean.
struct DumpDirectory {
  std::string previous;
  std::string path;
  std::vector<std::string> filenames{"screenshot_1_0001.png", "screenshot_2_0001.png", "screenshot_1_screenshot_2_osd_0001.png"};

  explicit DumpDirectory(const char* prefix) {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == nullptr) {
      throw std::runtime_error("getcwd failed");
    }

    previous = cwd;

    const char* tmp = std::getenv("TMPDIR");

    if (tmp == nullptr || tmp[0] == '\0') {
      tmp = std::getenv("TEMP");
    }
    if (tmp == nullptr || tmp[0] == '\0') {
      tmp = "/tmp";
    }

    std::string tmpl = std::string(tmp) + "/" + prefix + "XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');

#ifdef _WIN32
    // The Windows runner's MinGW lacks mkdtemp. Only use a directory we created.
    if (_mktemp_s(buf.data(), buf.size()) != 0 || _mkdir(buf.data()) != 0) {
      throw std::runtime_error("cannot create temporary dump directory");
    }
#else
    if (mkdtemp(buf.data()) == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
#endif

    path = buf.data();

    if (::chdir(path.c_str()) != 0) {
      ::rmdir(path.c_str());
      throw std::runtime_error("chdir to dump directory failed");
    }
  }

  ~DumpDirectory() {
    for (const std::string& name : filenames) {
      unlink((path + "/" + name).c_str());
    }

    if (::chdir(previous.c_str()) != 0) {
      std::fprintf(stderr, "warning: failed to restore working directory to %s\n", previous.c_str());
    }

    rmdir(path.c_str());
  }
};

// The two encodes carry the same source frame numbers but have different GOPs.
struct SeekSyncAction {
  const char* timestamp;
  int expected_picture;
  int direction;
  SDL_Keycode key{SDLK_UNKNOWN};
  SDL_Scancode scancode{SDL_SCANCODE_UNKNOWN};
  int click_x{-1};
};

const SeekSyncAction seek_sync_actions[] = {
    {"00:00:06.680", 167, 1},
    {"00:00:02.440", 61, -1},
    {"00:00:07.520", 188, 1},

    // At x=10 of 320, both the video and container durations round to picture 8.
    {nullptr, 8, -1, SDLK_UNKNOWN, SDL_SCANCODE_UNKNOWN, 10},

    // A millisecond timestamp exactly halfway between pictures 42 and 43.
    {"00:00:01.700", 42, 1},
    {nullptr, 43, 1, SDLK_D, SDL_SCANCODE_D},
    {"00:00:09.999", 249, 1},
    {"00:00:01.120", 28, -1},
    {nullptr, -1, 1, SDLK_RIGHT, SDL_SCANCODE_RIGHT},
    {nullptr, -1, 1, SDLK_RIGHT, SDL_SCANCODE_RIGHT},
    {nullptr, -1, -1, SDLK_LEFT, SDL_SCANCODE_LEFT},

    // Step off the keyframe. A failed seek must preserve both this picture
    // and the position of the next one, even across different GOP lengths.
    {nullptr, -1, 1, SDLK_D, SDL_SCANCODE_D},
    {nullptr, -1, 0, SDLK_PAGEUP, SDL_SCANCODE_PAGEUP},
    {nullptr, -1, 1, SDLK_D, SDL_SCANCODE_D},
};
constexpr size_t seek_sync_count = sizeof(seek_sync_actions) / sizeof(seek_sync_actions[0]);

std::string fixture_stem(const std::string& path) {
  const std::string name = path.substr(path.find_last_of("/\\") + 1);

  return name.substr(0, name.find_last_of('.'));
}

std::vector<std::string> seek_sync_dump_files(const std::vector<std::string>& files) {
  const std::string left = fixture_stem(files.at(0));
  const std::string right = fixture_stem(files.at(1));

  if (left == right) {
    throw std::runtime_error("seek-sync requires distinct fixture basenames");
  }

  std::vector<std::string> names;

  for (size_t i = 1; i <= seek_sync_count; ++i) {
    const std::string suffix = string_sprintf("_%04d.png", static_cast<int>(i));
    names.push_back(left + suffix);
    names.push_back(right + suffix);
    names.push_back(left + "_" + right + "_osd" + suffix);
  }

  return names;
}

// Decode the full-frame PNG exported by the application's F command, not
// the source media or a frame queued upstream of the synchronization logic.
int read_seek_sync_marker(const std::string& filename) {
  Demuxer demuxer(Side::Left(), "", filename, nullptr, nullptr);
  VideoDecoder decoder(Side::Left(), "", "", demuxer.video_codec_parameters(), UNSET_PEAK_LUMINANCE, nullptr, nullptr);

  AVPacketUniquePtr packet(av_packet_alloc(), [](AVPacket* p) { av_packet_free(&p); });
  AVFrameUniquePtr frame(av_frame_alloc(), [](AVFrame* f) { av_frame_free(&f); });

  if (!packet || !frame || !demuxer(*packet) || !decoder.send(packet.get()) || !decoder.receive(frame.get(), &demuxer)) {
    throw std::runtime_error("cannot decode seek-sync snapshot " + filename);
  }

  if (frame->format != AV_PIX_FMT_RGB24 || frame->width != 128 || frame->height != 96) {
    throw std::runtime_error("unexpected seek-sync snapshot format " + filename);
  }

  int number = 0;

  for (int bit = 0; bit < 8; ++bit) {
    if (frame->data[0][frame->height / 2 * frame->linesize[0] + 3 * (bit * 16 + 8)] > 128) {
      number |= 1 << bit;
    }
  }

  return number;
}

void print_pts_sequence(const char* label, const std::vector<double>& times) {
  std::fprintf(stderr, "%s", label);

  for (size_t i = 0; i < times.size(); ++i) {
    std::fprintf(stderr, "%s%.3f", i == 0 ? "" : " ", times[i]);
  }

  std::fprintf(stderr, "\n");
}

std::vector<double> unique_pts(const std::vector<double>& times) {
  std::vector<double> out;

  for (const double t : times) {
    if (out.empty() || std::fabs(t - out.back()) > 0.015) {
      out.push_back(t);
    }
  }

  return out;
}

bool pts_near(const double a, const double b) {
  return std::fabs(a - b) <= 0.015;
}

constexpr double kUnion48DenseKeyframeStep = 50.0 / 48.0;
constexpr double kUnion48SparseKeyframe = 5.208333;
constexpr double kUnionLatticeMatchTol = 0.022;
constexpr double kUnionStepCursorTol = 0.002;
constexpr double kUnionLatticeDedupS = 0.002;
constexpr double kUnionTol = 0.022;
constexpr double kUnionMinForwardStepS = 0.005;
constexpr double kUnionMaxForwardStepS = 1.12;

bool path_contains_basename(const std::string& path, const char* basename) {
  return path.find(basename) != std::string::npos;
}

std::vector<double> dedupe_sorted_union_lattice(std::vector<double> keys) {
  std::sort(keys.begin(), keys.end());
  std::vector<double> out;

  for (const double key : keys) {
    if (key < -0.001) {
      continue;
    }

    if (out.empty() || key - out.back() > kUnionLatticeDedupS) {
      out.push_back(key);
    }
  }

  return out;
}

std::vector<double> synthetic_union_lattice_dense_left_sparse_right(const double shift_s) {
  std::vector<double> keys;

  for (int n = 0; n <= 10; ++n) {
    keys.push_back(static_cast<double>(n) * kUnion48DenseKeyframeStep);
  }

  keys.push_back(kUnion48SparseKeyframe - shift_s);

  return dedupe_sorted_union_lattice(std::move(keys));
}

std::vector<double> synthetic_union_lattice_sparse_left_dense_right(const double shift_s) {
  std::vector<double> keys = {0.0, kUnion48SparseKeyframe};

  for (int n = 0; n <= 10; ++n) {
    keys.push_back(static_cast<double>(n) * kUnion48DenseKeyframeStep - shift_s);
  }

  return dedupe_sorted_union_lattice(std::move(keys));
}

bool union_lattice_forward_successor(const std::vector<double>& lattice, const double previous, double* successor) {
  for (const double key : lattice) {
    if (key > previous + kUnionStepCursorTol) {
      *successor = key;
      return true;
    }
  }

  return false;
}

bool near_union_lattice(const double observed, const double expected) {
  return std::fabs(observed - expected) <= kUnionLatticeMatchTol;
}

void print_pts_stdout(const char* label, const std::vector<double>& times) {
  std::printf("%s", label);

  for (size_t i = 0; i < times.size(); ++i) {
    std::printf("%s%.3f", i == 0 ? "" : " ", times[i]);
  }

  std::printf("\n");
}

std::vector<double> parse_timestamp_prefixes(const std::string& output, const char* prefix) {
  std::vector<double> times;
  const std::string needle(prefix);
  size_t pos = 0;

  while ((pos = output.find(needle, pos)) != std::string::npos) {
    pos += needle.size();

    const size_t end = output.find_first_of("\r\n", pos);
    const std::string token = output.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    double seconds = 0.0;

    if (parse_hhmmss(token, &seconds)) {
      times.push_back(seconds);
    }
  }

  return times;
}

std::vector<double> copied_positions(const std::string& output) {
  return parse_timestamp_prefixes(output, "Copied to clipboard: ");
}

// The decoder's landing verification already checks the owner demuxer PTS.
// Check the observed comparison timeline independently, not the requested target.
bool append_verified_union_landings(std::vector<double>& times, const std::vector<playback_keyframe::KeyframeNavigationLandingObservation>& landings) {
  for (size_t i = 0; i < landings.size(); ++i) {
    const auto& landing = landings[i];

    if (landing.verification_status != playback_keyframe::KeyframeNavigationStatus::None || !landing.actual_owner_demuxer_valid || !landing.actual_comparison_timeline_valid ||
        std::fabs(landing.actual_comparison_timeline_seconds - landing.requested_comparison_timeline_seconds) > kUnionTol) {
      std::fprintf(
          stderr,
          "FAIL union-time-shift landing %zu owner=%s right=%zu status=%d owner_demuxer=%.3f expected=%.3f comparison=%.3f expected=%.3f valid=%d/%d\n",
          i,
          landing.candidate_owner == SideType::Left ? "left" : "right",
          landing.active_right_index,
          static_cast<int>(landing.verification_status),
          landing.actual_owner_demuxer_seconds,
          landing.requested_owner_demuxer_seconds,
          landing.actual_comparison_timeline_seconds,
          landing.requested_comparison_timeline_seconds,
          landing.actual_owner_demuxer_valid,
          landing.actual_comparison_timeline_valid);

      return false;
    }

    times.push_back(landing.actual_comparison_timeline_seconds);
  }

  return true;
}

void push_relative_seek(const int direction) {
  if (direction > 0) {
    push_keydown(SDLK_RIGHT, SDL_SCANCODE_RIGHT, 0);
  } else {
    push_keydown(SDLK_LEFT, SDL_SCANCODE_LEFT, 0);
  }
}

void print_stress_failure(const Scenario scenario, const char* message, const std::vector<double>& times, const double expected_storm) {
  std::fprintf(stderr, "FAIL %s iteration=%s events_pushed=%d watchdog=%s", scenario_name(scenario), stress_iteration_label(), events_pushed.load(), watchdog_fired.load() ? "fired" : "idle");

  if (times.size() > 0) {
    std::fprintf(stderr, " T0=%.3f", times[0]);
  }

  if (times.size() > 1) {
    std::fprintf(stderr, " T1=%.3f storm=%.3f expected_storm=%.3f", times[1], times[1] - times[0], expected_storm);
  }

  if (times.size() > 2) {
    std::fprintf(stderr, " T2=%.3f T2-T1=%.3f", times[2], times[2] - times[1]);
  }

  if (!times.empty()) {
    std::fprintf(stderr, " last_pts=%.3f", times.back());
  }

  std::fprintf(stderr, " %s\n", message);
}

// SDL3 clipboard operations belong on the main thread. Wait for the write
// before queuing the paste key so the event cannot read the previous value.
bool set_test_clipboard(const char* text) {
  struct Request {
    const char* text;
    bool success;
  } request{text, false};

  const auto write = [](void* data) {
    auto& request = *static_cast<Request*>(data);
    request.success = SDL_SetClipboardText(request.text);

    if (!request.success) {
      std::fprintf(stderr, "FAIL setting clipboard text: %s\n", SDL_GetError());
    }
  };

  if (!SDL_RunOnMainThread(write, &request, true)) {
    std::fprintf(stderr, "FAIL scheduling clipboard write: %s\n", SDL_GetError());
    return false;
  }

  return request.success;
}

void run_event_script(const Scenario scenario, const Uint32 existing_window_id, std::atomic<bool>& finished, const IntegrationStdoutCapture& capture, const std::vector<std::string>& seek_sync_files, SyncPlaybackTiming& timing) {
  // The main thread writes the clipboard before logging the copied position.
  // Observe that write before the helper replaces the clipboard for a paste.
  const auto wait_for_copy = [&](size_t count) {
    for (int tries = 0; tries < 60 && !finished.load(); ++tries) {
      if (copied_positions(capture.snapshot()).size() >= count) {
        return true;
      }

      sleep_ms(50);
    }

    return false;
  };

  const int watchdog_ticks = watchdog_ticks_for(scenario);

  std::thread watchdog([scenario, watchdog_ticks, &finished]() {
    for (int i = 0; i < watchdog_ticks && !finished.load(); ++i) {
      sleep_ms(100);
    }

    if (!finished.load()) {
      watchdog_fired.store(true);
      std::fprintf(stderr, "watchdog: pushing SDL_QUIT after %ds deadline (%s iteration=%s)\n", watchdog_ticks / 10, scenario_name(scenario), stress_iteration_label());
      push_quit();
    }
  });

  // Construction already created Display/SDL. operator() starts workers
  // immediately after this thread is launched; wait for first frames.
  sleep_ms(1000);

  const bool qualify = scenario == Scenario::MetricWindow;

  if (qualify || scenario == Scenario::HdrSequenceMetrics || scenario == Scenario::HdrVmaf || scenario == Scenario::HdrPerceptual || scenario == Scenario::SimpleVqa) {
    auto browse = [](int offset) {
      for (int i = 0; i < std::abs(offset); ++i) {
        if (offset > 0) {
          push_keydown(SDLK_A, SDL_SCANCODE_A, 0);
        } else {
          push_keydown(SDLK_D, SDL_SCANCODE_D, 0);
        }
      }

      sleep_ms(150);
    };

    const bool live = std::getenv("PIXVQA_TEST_LIVE") != nullptr;

    const auto wait_for = [&](const char* text, size_t since = 0) {
      for (int i = 0; i < watchdog_ticks * 5 && !finished.load() && !watchdog_fired.load(); ++i) {
        const auto output = capture.snapshot();
        if (output.find(text, since) != std::string::npos) {
          return;
        }

        if (qualify && !live && output.find("Capture paused") != std::string::npos) {
          std::fprintf(stderr, "FAIL capture needs frames outside the test buffer\n");
          push_quit();
          return;
        }

        sleep_ms(20);
      }
    };

    if (qualify || scenario == Scenario::HdrVmaf || scenario == Scenario::HdrPerceptual || scenario == Scenario::SimpleVqa) {
      // Freeze the loop on its oldest frame. Both requests must see
      // the same window and M must use a separate flush for VMAF.
      const bool simple = scenario == Scenario::SimpleVqa;
      const int frames = qualify ? metric_window_size() : simple ? 64 : 6;

      sleep_ms(qualify ? 2500 + 45 * frames : simple ? 4500 : vmaf_uhd() ? 4000 : 1500);
      push_keydown(SDLK_COMMA, SDL_SCANCODE_COMMA, 0);
      sleep_ms(120);

      push_keydown(SDLK_COMMA, SDL_SCANCODE_COMMA, 0);
      sleep_ms(120);
      browse(frames + 2);

      auto start = SDL_GetTicks();

      const auto elapsed = [&](const char* mode) {
        const auto now = SDL_GetTicks();

        if (qualify) {
          std::fprintf(stderr, "metrics-window %s %" PRIu64 " ms\n", mode, static_cast<uint64_t>(now - start));
        }

        start = now;
      };

      if (!simple) {
        push_keydown(SDLK_M, SDL_SCANCODE_M, 0);
        wait_for("PixVQA #1 ");

        elapsed("frame");
      }

      push_keydown(SDLK_M, SDL_SCANCODE_M, 0, SDL_KMOD_CTRL);
      wait_for(simple ? "PixVQA #1 " : "PixVQA #2 ");

      elapsed("buffer");

      const bool restart = qualify && std::getenv("PIXVQA_TEST_RESTART");

      if (restart) {
        // Interrupt a partial capture by swapping sides, then restore them.
        // The next capture must contain only the new request's samples.
        push_keydown(SDLK_M, SDL_SCANCODE_M, 0, SDL_KMOD_ALT);
        wait_for("Capture paused");

        push_keydown(SDLK_S, SDL_SCANCODE_S, 0);
        wait_for("Capture cancelled. The comparison changed.");
        sleep_ms(500);

        push_keydown(SDLK_S, SDL_SCANCODE_S, 0);
        sleep_ms(300);

        start = SDL_GetTicks();
      }

      const auto since = capture.snapshot().size();

#ifdef TEST_WRAP_SEEK
      time_presentations.store(qualify);
#endif

      push_keydown(SDLK_M, SDL_SCANCODE_M, 0, SDL_KMOD_ALT);

      if ((qualify || scenario == Scenario::HdrPerceptual) && live) {
        wait_for("Capture paused", since);
        push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
      }

      wait_for(simple ? "PixVQA #2 " : restart ? "PixVQA #4 " : "PixVQA #3 ");

#ifdef TEST_WRAP_SEEK
      time_presentations.store(false);
#endif

      elapsed("capture");
    } else {
      // Stream from the oldest displayed position. Already buffered
      // successors alone cannot fill 1.6 s. Wait for forward playback.
      push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
      sleep_ms(100);
      browse(60);

      push_keydown(SDLK_M, SDL_SCANCODE_M, 0, SDL_KMOD_ALT);
      wait_for("Capture paused");

      push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
      wait_for("PixVQA #1 ");
      sleep_ms(350);

      push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
      sleep_ms(100);

      // Ctrl+M must include frames newer than this cursor and preserve
      // order even if we swap immediately afterwards.
      browse(60);
      browse(-16);

      push_keydown(SDLK_M, SDL_SCANCODE_M, 0, SDL_KMOD_CTRL);
      sleep_ms(100);
      push_keydown(SDLK_S, SDL_SCANCODE_S, 0);
      wait_for("PixVQA #2 ");
      sleep_ms(120);

      // The remaining 34 pairs can only yield partial coverage.
      push_keydown(SDLK_M, SDL_SCANCODE_M, 0, SDL_KMOD_ALT);
      wait_for("PixVQA #3 ");
    }
  } else if (scenario == Scenario::FrameMetrics || scenario == Scenario::HdrFrameMetrics) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(100);

    const auto wait_for = [&](const char* text) {
      const int polls = scenario == Scenario::HdrFrameMetrics && std::getenv("PIXVQA_TEST_CVQA") ? 5250 : 150;

      for (int i = 0; i < polls && !finished.load(); ++i) {
        if (capture.snapshot().find(text) != std::string::npos) {
          break;
        }

        sleep_ms(20);
      }
    };

    push_keydown(SDLK_M, SDL_SCANCODE_M, 0);
    wait_for(scenario == Scenario::FrameMetrics ? "Metrics: [" : "PixVQA #1 ");

    if (std::getenv("PIXVQA_BIN")) {
      if (scenario == Scenario::HdrFrameMetrics) {
        push_keydown(SDLK_N, SDL_SCANCODE_N, 0);
      }

      // Change sides before the delayed worker answers. A result always
      // describes the original request, including while playback is paused.
      push_keydown(SDLK_S, SDL_SCANCODE_S, 0);
      wait_for(scenario == Scenario::FrameMetrics ? "PixVQA: [" : "PixVQA #1 ");

      push_keydown(SDLK_M, SDL_SCANCODE_M, 0);
      wait_for(scenario == Scenario::FrameMetrics ? "[swapped] PSNR(" : "PixVQA #2 ");
    }
  } else if (scenario == Scenario::EventInjection) {
    // Display::handle_event does not filter KEYDOWN by windowID. ScopeManager
    // only consumes events with a non-zero id that matches an open scope.
    // windowID 0 is the case we need to prove is accepted.
    std::fprintf(stderr, "event-injection: first SDL window id=%u; injecting renderer reset followed by Tab with windowID=0\n", existing_window_id);

    // Change sampling on both sides of a reset to exercise the recreated texture.
    push_keydown(SDLK_T, SDL_SCANCODE_T, 0);

    // Simulate SDL notifying us that GPU textures have been lost. The next
    // input event must still be handled after rebuilding display resources.
    SDL_Event reset_event{};
    reset_event.type = SDL_EVENT_RENDER_DEVICE_RESET;

    if (SDL_PushEvent(&reset_event)) {
      events_pushed.fetch_add(1);
    } else {
      std::fprintf(stderr, "FAIL injecting SDL_EVENT_RENDER_DEVICE_RESET: %s\n", SDL_GetError());
    }

    sleep_ms(200);
    push_keydown(SDLK_T, SDL_SCANCODE_T, 0);
    push_keydown(SDLK_TAB, SDL_SCANCODE_TAB, 0);
    sleep_ms(300);
  } else if (scenario == Scenario::PipeSeek) {
    // Each rejected command must leave the paused picture and its neighbours intact.
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(150);
    push_copy_timestamp();
    wait_for_copy(1);

    push_keydown(SDLK_LEFT, SDL_SCANCODE_LEFT, 0);
    sleep_ms(100);
    push_keydown(SDLK_RIGHT, SDL_SCANCODE_RIGHT, 0);
    sleep_ms(100);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, SDL_KMOD_SHIFT);
    sleep_ms(100);
    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(100);

    push_keydown(SDLK_EQUALS, SDL_SCANCODE_EQUALS, 0);
    sleep_ms(100);

    interactive_crop(SDLK_B, SDL_SCANCODE_B, 40, 25, 240, 125);
    dump_display_filters();
    push_copy_timestamp();
    wait_for_copy(2);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0);
    sleep_ms(150);
    push_copy_timestamp();
    wait_for_copy(3);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0);
    sleep_ms(150);
    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
    sleep_ms(200);
    push_copy_timestamp();
    wait_for_copy(4);

    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(450);
    push_copy_timestamp();
    wait_for_copy(5);
  } else if (scenario == Scenario::Seek) {
    // Pause so the copied PTS is a stable pre-seek landing, not a moving playhead.
    // The seek transaction itself does not consult play_; pause only freezes fetch.
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(400);
    push_copy_timestamp();
    sleep_ms(300);

    // RIGHT/LEFT are relative ±1.0s (SDL_KMOD_NONE). begin_input_frame clears
    // seek_from_start, so these are not timeline-from-start seeks.
    push_keydown(SDLK_RIGHT, SDL_SCANCODE_RIGHT, 0);
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(300);

    push_keydown(SDLK_LEFT, SDL_SCANCODE_LEFT, 0);
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(300);

    // Ordinary forward seeks past EOF: advance near clip end, then one more +1s
    // should fail; demuxers restore and the displayed left PTS stays stable.
    for (int i = 0; i < 3; ++i) {
      push_keydown(SDLK_RIGHT, SDL_SCANCODE_RIGHT, 0);
      sleep_ms(450);
    }

    push_copy_timestamp();
    sleep_ms(300);
    push_keydown(SDLK_RIGHT, SDL_SCANCODE_RIGHT, 0);
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(300);

    // At 1.7875 s, ordinary backward seeking lands on 1.760 instead of the nearer 1.800.
    push_seek_click(143);
    sleep_ms(450);
    push_copy_timestamp();
    wait_for_copy(6);
  } else if (scenario == Scenario::SeekSync) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);

    for (size_t i = 0; i < seek_sync_count && !finished.load(); ++i) {
      const auto& action = seek_sync_actions[i];

      if (action.click_x >= 0) {
        push_seek_click(action.click_x);
      } else if (action.timestamp != nullptr) {
        if (!set_test_clipboard(action.timestamp)) {
          break;
        }

        push_keydown(SDLK_V, SDL_SCANCODE_V, 0, clipboard_mod());
      } else {
        push_keydown(action.key, action.scancode, 0, action.key == SDLK_D ? SDL_KMOD_SHIFT : SDL_KMOD_NONE);
      }

      // Allow the paused comparison to finish draining and resynchronizing
      // independently encoded GOPs on slower CI runners before sampling.
      sleep_ms(action.key == SDLK_LEFT || action.key == SDLK_RIGHT ? 2000 : 750);
      push_keydown(SDLK_F, SDL_SCANCODE_F, 0);

      // Export first: F forces a refresh, while Ctrl/Cmd+C reads the
      // timestamp of the most recently rendered frame. Copying before F
      // can sample a different frame during post-seek synchronization.
      const std::string saved = "Saved " + seek_sync_files[3 * i] + ", " + seek_sync_files[3 * i + 1] + " and " + seek_sync_files[3 * i + 2];
      bool observed = false;

      for (int tries = 0; tries < 60 && !finished.load(); ++tries) {
        if (capture.snapshot().find(saved) != std::string::npos) {
          observed = true;
          break;
        }

        sleep_ms(50);
      }

      if (!observed) {
        std::fprintf(stderr, "FAIL seek-sync checkpoint %zu did not export frames\n", i + 1);
        break;
      }

      // Wait for the export's refresh, then request and observe the copied
      // timestamp before issuing the next seek or overwriting the clipboard.
      push_copy_timestamp();

      if (!wait_for_copy(i + 1)) {
        std::fprintf(stderr, "FAIL seek-sync checkpoint %zu did not copy timestamp\n", i + 1);
        break;
      }
    }
  } else if (scenario == Scenario::ClipboardSeek) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);

    size_t copies = 0;

    for (const char* timestamp : {"00:00:05.208", "00:00:05.208333", "0"}) {
      if (!set_test_clipboard(timestamp)) {
        break;
      }

      push_keydown(SDLK_V, SDL_SCANCODE_V, 0, clipboard_mod());
      sleep_ms(1200);
      push_copy_timestamp();

      if (!wait_for_copy(++copies)) {
        std::fprintf(stderr, "FAIL clipboard seek did not copy timestamp %zu\n", copies);
        break;
      }
    }
  } else if (scenario == Scenario::StillSeek || scenario == Scenario::StartupStillSeek) {
    if (scenario == Scenario::StillSeek) {
      // Seek after both JPEG decoders have reached EOF and confirmed a single picture.
      push_relative_seek(1);
      sleep_ms(600);
    }

    // The startup case already sought past EOF before either still was displayed.
    push_keydown(SDLK_F, SDL_SCANCODE_F, 0);
    sleep_ms(500);
  } else if (scenario == Scenario::SyncMismatch || scenario == Scenario::SeekAutoFps || scenario == Scenario::SeekPrecision || scenario == Scenario::SeekShift) {
    // Sample natural playback, then both sides of each paused comparison.
    size_t copies = 0;

    const auto copy = [&]() {
      push_copy_timestamp();
      wait_for_copy(++copies);
    };

    const auto sample_pair = [&]() {
      sleep_ms(500);
      copy();
      toggle_swap();
      copy();
    };

    sleep_ms(800);
    copy();
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);

    // At x=189 the nearest pictures exceed the playback tolerance in
    // both native-rate fixtures. At 60 fps, 0.375 and 1.125 are ties.
    int click_x = 189;
    const char* timestamp = "0.981250";

    if (scenario == Scenario::SeekAutoFps) {
      click_x = 40;
      timestamp = "1.125";
    } else if (scenario == Scenario::SeekPrecision) {
      // At 0.396 the millisecond clock picks one picture too early.
      // At 1.1041 it picks one too late. Follow the finer clock both ways.
      click_x = 132;
      timestamp = "1.104100";
    }

    push_seek_click(click_x);
    sample_pair();

    if (set_test_clipboard(timestamp)) {
      push_keydown(SDLK_V, SDL_SCANCODE_V, 0, clipboard_mod());
    }

    sample_pair();

    if (scenario == Scenario::SeekShift) {
      // The left rounds up to 1.000, the right rounds down. Moving one
      // right frame from the rounded left timestamp would skip a picture.
      push_keydown(SDLK_EQUALS, SDL_SCANCODE_EQUALS, 0);
      sample_pair();

      // Switch to the other 30 fps input when present before undoing.
      push_keydown(SDLK_TAB, SDL_SCANCODE_TAB, 0);
      sleep_ms(200);
      push_keydown(SDLK_MINUS, SDL_SCANCODE_MINUS, 0);
      sample_pair();
    }

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
    sample_pair();

    if (scenario == Scenario::SeekShift) {
      push_seek_click(0);
      sample_pair();
      push_seek_click(319);
      sample_pair();
    } else if (scenario == Scenario::SeekPrecision) {
      // Ten frames must keep their exact duration on a millisecond clock.
      push_keydown(SDLK_EQUALS, SDL_SCANCODE_EQUALS, 0, SDL_KMOD_CTRL);
      sample_pair();

      if (set_test_clipboard(timestamp)) {
        push_keydown(SDLK_V, SDL_SCANCODE_V, 0, clipboard_mod());
      }

      sample_pair();
    } else {
      // Native 24 and 23.976 fps remain independent even at the first
      // interval. With fps=60 both outputs should follow the 60 fps clock.
      if (set_test_clipboard(scenario == Scenario::SyncMismatch ? "0.020900" : "1.008400")) {
        push_keydown(SDLK_V, SDL_SCANCODE_V, 0, clipboard_mod());
      }

      sample_pair();
    }
  } else if (scenario == Scenario::MixedRateKeyframes || scenario == Scenario::ShiftAcrossTab) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(200);

    const auto paste = [](const char* timestamp) {
      if (set_test_clipboard(timestamp)) {
        push_keydown(SDLK_V, SDL_SCANCODE_V, 0, clipboard_mod());
      }

      sleep_ms(500);
    };

    if (scenario == Scenario::MixedRateKeyframes) {
      paste("0.96");

      for (int i = 0; i < 3; ++i) {
        push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
        sleep_ms(500);
      }
    } else {
      paste("1.0");
      push_keydown(SDLK_EQUALS, SDL_SCANCODE_EQUALS, 0);
      sleep_ms(500);

      push_keydown(SDLK_TAB, SDL_SCANCODE_TAB, 0);
      sleep_ms(200);
      paste("1.0");
      toggle_swap();
      push_copy_timestamp();
      wait_for_copy(1);

      push_keydown(SDLK_TAB, SDL_SCANCODE_TAB, 0);
      sleep_ms(200);
      push_copy_timestamp();
      wait_for_copy(2);
    }
  } else if (scenario == Scenario::EmptyCrop) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(200);
    interactive_crop(SDLK_B, SDL_SCANCODE_B, 40, 25, 240, 125);
  } else if (SyncPlaybackTiming::applies_to(scenario)) {
    // Exercise normal playback, then count exact steps from a known position.
    push_keydown(SDLK_TAB, SDL_SCANCODE_TAB, 0);
    std::this_thread::sleep_until(timing.started + std::chrono::seconds(2));
    timing.pause_requested = SyncPlaybackTiming::Clock::now();

    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    push_copy_timestamp();
    sleep_ms(200);

    push_seek_click(0);
    sleep_ms(600);
    push_copy_timestamp();
    sleep_ms(100);

    const auto copy_both_rights = []() {
      toggle_swap();
      push_copy_timestamp();
      push_keydown(SDLK_TAB, SDL_SCANCODE_TAB, 0);
      sleep_ms(200);
      push_copy_timestamp();
      sleep_ms(200);
    };

    if (scenario == Scenario::QuantizedSync) {
      // Check the landing before stepping can hide a one-frame mismatch.
      copy_both_rights();
      toggle_swap();
    }

    for (int i = 0; i < 5; ++i) {
      push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
    }

    sleep_ms(500);
    push_copy_timestamp();
    copy_both_rights();
  } else if (scenario == Scenario::TimeShiftSync) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(200);

    if (set_test_clipboard("1.2")) {
      push_keydown(SDLK_V, SDL_SCANCODE_V, 0, clipboard_mod());
    }

    sleep_ms(600);
    push_copy_timestamp();

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
    sleep_ms(400);
    push_copy_timestamp();

    push_keydown(SDLK_S, SDL_SCANCODE_S, 0);
    sleep_ms(200);
    push_copy_timestamp();

    push_keydown(SDLK_S, SDL_SCANCODE_S, 0);
    push_keydown(SDLK_PAGEUP, SDL_SCANCODE_PAGEUP, 0);
    sleep_ms(600);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::SharedDecoderEof) {
    sleep_ms(900);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::UnequalDurationLoop) {
    // The short clip is already over and the 50-picture buffer never fills.
    sleep_ms(400);

    for (int i = 0; i < 4; ++i) {
      push_copy_timestamp();
      sleep_ms(150);
    }
  } else if (scenario == Scenario::FrameNavigation) {
    // Pause isolates one-frame movement from continuous fetch. SPACE
    // toggles play_ to false; Shift+D still fetches via
    // forward_navigate_frames, and Shift+A still enters the seek path.
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);
    push_copy_timestamp();
    sleep_ms(200);

    // Shift only — do not combine with the clipboard modifier.
    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
    sleep_ms(500);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, SDL_KMOD_SHIFT);
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::StartupForwardSeek) {
    push_copy_timestamp();
    wait_for_copy(1);

    toggle_swap();
    push_copy_timestamp();
    wait_for_copy(2);
  } else if (scenario == Scenario::StartupKeyframe) {
    // The initial seek was queued before playback started.
    push_copy_timestamp();
    wait_for_copy(1);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
    sleep_ms(300);
    push_copy_timestamp();
    wait_for_copy(2);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(600);
    push_copy_timestamp();
    wait_for_copy(3);
  } else if (scenario == Scenario::KeyframeNavigation) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);
    push_keydown(SDLK_LEFT, SDL_SCANCODE_LEFT, 0);
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(900);
    push_copy_timestamp();
    sleep_ms(200);

    // No next keyframe at the end of the two-keyframe fixture.
    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(900);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(900);
    push_copy_timestamp();
    sleep_ms(200);

    // No previous keyframe at the beginning either.
    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(900);
    push_copy_timestamp();
    sleep_ms(200);

    // Seek to the final keyframe, play into its GOP, then request a next
    // keyframe that does not exist. Rejected navigation must not rewind.
    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(900);

    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(1000);

    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(900);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::KeyframeNavigationEof || scenario == Scenario::KeyframeNavigationEofRecovery) {
    // Let playback reach the shorter clip's last frame before pausing.
    sleep_ms(3800);
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::KeyframeNavigationGop25) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);
    push_keydown(SDLK_RIGHT, SDL_SCANCODE_RIGHT, 0, SDL_KMOD_SHIFT);
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::KeyframeNavigationAsymmetric) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);
    push_keydown(SDLK_RIGHT, SDL_SCANCODE_RIGHT, 0, SDL_KMOD_SHIFT);
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);

    push_keydown(SDLK_A, SDL_SCANCODE_A, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    sleep_ms(700);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::KeyframeNavigationUnionTimeShift) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);

    const char* frame_shift = std::getenv("KEYFRAME_NAV_FRAME_SHIFT");

    if (frame_shift != nullptr && frame_shift[0] != '\0') {
      const int presses = std::max(1, std::atoi(frame_shift));

      for (int i = 0; i < presses; ++i) {
        push_keydown(SDLK_EQUALS, SDL_SCANCODE_EQUALS, 0, SDL_KMOD_CTRL);
        sleep_ms(500);
      }

      sleep_ms(400);
    }

    const char* warmup_env = std::getenv("KEYFRAME_NAV_WARMUP_D");
    const int warmup_d = (warmup_env != nullptr && warmup_env[0] != '\0') ? std::max(0, std::atoi(warmup_env)) : 0;

    for (int i = 0; i < warmup_d; ++i) {
      push_keydown(SDLK_D, SDL_SCANCODE_D, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
      sleep_ms(900);
    }

    sleep_ms(300);
    push_copy_timestamp();
    sleep_ms(200);

    const char* steps_env = std::getenv("KEYFRAME_NAV_STEPS");
    const int step_count = (steps_env != nullptr && steps_env[0] != '\0') ? std::max(1, std::atoi(steps_env)) : 3;
    const char* backward_env = std::getenv("KEYFRAME_NAV_BACKWARD");

    const bool backward = backward_env != nullptr && backward_env[0] == '1';
    const SDL_Keycode key = backward ? SDLK_A : SDLK_D;
    const SDL_Scancode scan = backward ? SDL_SCANCODE_A : SDL_SCANCODE_D;

    for (int i = 0; i < step_count; ++i) {
      push_keydown(key, scan, 0, static_cast<SDL_Keymod>(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
      sleep_ms(2000);
      push_copy_timestamp();
      sleep_ms(250);
    }
  } else if (scenario == Scenario::BufferForwardOnly || scenario == Scenario::BufferPingPong) {
    // Fill the 3-slot history, pause so offset 0 stays on the newest frame,
    // then slow to 1/16x so timer-driven steps are ~640 ms. J is the
    // ordinary playback-speed control (6 presses per octave).
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(300);

    for (int i = 0; i < 24; ++i) {
      push_keydown(SDLK_J, SDL_SCANCODE_J, 0);
    }

    sleep_ms(200);
    push_copy_timestamp();
    sleep_ms(200);

    if (scenario == Scenario::BufferForwardOnly) {
      push_keydown(SDLK_PERIOD, SDL_SCANCODE_PERIOD, 0);
    } else {
      push_keydown(SDLK_COMMA, SDL_SCANCODE_COMMA, 0);
    }

    // Period/comma pauses decode and starts timer-driven offset updates.
    // The first step is armed on that same iteration after refresh.
    // 1/16x makes each step ~640 ms; copy every 200 ms and collapse
    // consecutive duplicates so we recover the logical sequence.
    for (int i = 0; i < 18; ++i) {
      sleep_ms(200);
      push_copy_timestamp();
    }

    sleep_ms(200);
  } else if (scenario == Scenario::SeekBurstForward || scenario == Scenario::SeekBurstMixed) {
    // Pause so clipboard copies are a stable playhead and the post-storm
    // Shift+D health probe is a one-frame fetch, not continuous playback.
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(400);
    push_copy_timestamp();
    sleep_ms(300);

    if (scenario == Scenario::SeekBurstForward) {
      // Same-poll accumulation: five RIGHT with no delay.
      for (int i = 0; i < 5; ++i) {
        push_relative_seek(1);
      }

      // Faster-than-service burst. Drain/seek is tens of ms; 10 ms spacing
      // lets later events queue while the first transaction is still running.
      for (int i = 0; i < 5; ++i) {
        push_relative_seek(1);
        sleep_ms(10);
      }

      sleep_ms(1200);
    } else {
      // Move well into the 20 s clip before LEFT events so we stay off 0.
      for (int i = 0; i < 5; ++i) {
        push_relative_seek(1);
      }

      sleep_ms(800);

      const int mixed[] = {1, 1, 1, 1, 1, -1, -1, -1, 1, 1, 1, 1, -1, -1};

      for (const int direction : mixed) {
        push_relative_seek(direction);
        sleep_ms(10);
      }

      sleep_ms(2000);
    }

    push_copy_timestamp();
    sleep_ms(300);
    push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
    sleep_ms(500);
    push_copy_timestamp();
    sleep_ms(200);
  } else if (scenario == Scenario::CropCopy) {
    // Window and generated clips are both 320x180. Distinct drags produce
    // distinct crop= tokens in the Shift+X filter dump. Do not hard-code the
    // mapped pixels; later assertions compare those captured tokens.
    const int left_x0 = 20, left_y0 = 20, left_x1 = 140, left_y1 = 100;
    const int right1_x0 = 50, right1_y0 = 40, right1_x1 = 170, right1_y1 = 120;
    const int right0_x0 = 30, right0_y0 = 50, right0_x1 = 150, right0_y1 = 130;
    const int right1_again_x0 = 70, right1_again_y0 = 20, right1_again_x1 = 190, right1_again_y1 = 90;

    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(400);

    // 1. Normal Ctrl+Shift+L: crop logical left, give R0 and R1 different crops,
    //    leave R2 uncropped, copy visual left to all rights, then undo.
    interactive_crop(SDLK_L, SDL_SCANCODE_L, left_x0, left_y0, left_x1, left_y1);
    dump_display_filters();
    toggle_swap();
    dump_display_filters();
    toggle_swap();

    select_right_video(1);
    interactive_crop(SDLK_R, SDL_SCANCODE_R, right1_x0, right1_y0, right1_x1, right1_y1);
    dump_display_filters();

    select_right_video(0);
    interactive_crop(SDLK_R, SDL_SCANCODE_R, right0_x0, right0_y0, right0_x1, right0_y1);
    dump_display_filters();

    copy_visual_left_crop_to_others();
    dump_display_filters();
    select_right_video(1);
    dump_display_filters();
    select_right_video(2);
    dump_display_filters();

    undo_last_crop();
    select_right_video(0);
    dump_display_filters();
    select_right_video(1);
    dump_display_filters();
    select_right_video(2);
    dump_display_filters();

    // 2. Swapped Ctrl+Shift+L: R1 on visual left is the source. Only the visual
    //    right (logical left) is a destination.
    select_right_video(1);
    toggle_swap();
    copy_visual_left_crop_to_others();
    dump_display_filters();

    select_right_video(0);
    dump_display_filters();
    select_right_video(2);
    dump_display_filters();

    undo_last_crop();
    select_right_video(0);
    dump_display_filters();
    select_right_video(1);
    dump_display_filters();
    select_right_video(2);
    dump_display_filters();

    toggle_swap();

    // 3. Ctrl+Shift+R normal (current right -> logical left) then swapped
    //    (logical left -> current right).
    select_right_video(1);
    copy_visual_right_crop_to_left();
    dump_display_filters();
    select_right_video(0);
    dump_display_filters();

    undo_last_crop();
    select_right_video(1);
    dump_display_filters();

    select_right_video(0);
    toggle_swap();
    copy_visual_right_crop_to_left();
    dump_display_filters();

    undo_last_crop();
    dump_display_filters();
    toggle_swap();

    // 4. Undo keeps the concrete side from the operation, not the later
    //    selected right. Crop R1, switch to R2, Backspace.
    select_right_video(1);
    interactive_crop(SDLK_R, SDL_SCANCODE_R, right1_again_x0, right1_again_y0, right1_again_x1, right1_again_y1);
    dump_display_filters();
    select_right_video(2);
    dump_display_filters();

    undo_last_crop();
    dump_display_filters();
    select_right_video(1);
    dump_display_filters();

    // 5. Ctrl+L/R follow visual sides and only the displayed video.
    clear_visual_left_crop();
    dump_display_filters();
    undo_last_crop();
    clear_visual_right_crop();

    if (!wait_for_crop_copy_post_ctrl_r_clear_state()) {
      push_quit();
      finished.store(true);
      watchdog.join();

      return;
    }

    dump_display_filters();
    select_right_video(0);
    dump_display_filters();
    undo_last_crop();
    select_right_video(1);
    dump_display_filters();

    toggle_swap();
    clear_visual_left_crop();
    dump_display_filters();
    select_right_video(0);
    dump_display_filters();

    undo_last_crop();
    select_right_video(1);
    clear_visual_right_crop();
    dump_display_filters();

    undo_last_crop();
    dump_display_filters();
    toggle_swap();
  } else if (scenario == Scenario::VfrLoop) {
    // Sample after the first wrap, well beyond the initial long hold.
    sleep_ms(1600);

    for (int i = 0; i < 36; ++i) {
      push_copy_timestamp();
      sleep_ms(50);
    }

#ifdef TEST_WRAP_SEEK
  } else if (captures_pictures(scenario)) {
    // Give instrumented builds time to present the sample in order.
    sleep_ms(1000);
  } else if (scenario == Scenario::Fps || scenario == Scenario::FpsCatchup) {
    // Read the first full second before holding X itself forces extra redraws.
    sleep_ms(300);
    push_keydown(SDLK_X, SDL_SCANCODE_X, 0);
    sleep_ms(400);
  } else if (scenario == Scenario::FailedUndo || scenario == Scenario::FailedRestore) {
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(200);

    interactive_crop(SDLK_B, SDL_SCANCODE_B, 40, 25, 240, 125);
    dump_display_filters();
    push_copy_timestamp();
    wait_for_copy(1);

    fail_seek.store(true);
    undo_last_crop();

    if (!finished.load()) {
      dump_display_filters();
      push_copy_timestamp();
      wait_for_copy(2);

      push_keydown(SDLK_D, SDL_SCANCODE_D, 0, SDL_KMOD_SHIFT);
      sleep_ms(300);
      push_copy_timestamp();
      wait_for_copy(3);
    }
#endif
  } else if (scenario == Scenario::InteractiveCrop) {
    // Left dest is 160x90 after post-scale; right dest stays 320x180. Canvas
    // is 320x180. The same window drag must become crop=120:80:20:20 in
    // 320x180 crop-space, not dest-space crop=60:40:10:10.
    const int x0 = 20, y0 = 20, x1 = 140, y1 = 100;

    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(400);

    dump_display_filters();
    interactive_crop(SDLK_B, SDL_SCANCODE_B, x0, y0, x1, y1);
    dump_display_filters();

    interactive_crop(SDLK_L, SDL_SCANCODE_L, x0, y0, x1, y1);
    dump_display_filters();
    undo_last_crop();
    dump_display_filters();

    interactive_crop(SDLK_R, SDL_SCANCODE_R, x0, y0, x1, y1);
    dump_display_filters();

    toggle_swap();
    interactive_crop(SDLK_L, SDL_SCANCODE_L, x0, y0, x1, y1);
    dump_display_filters();
  } else if (scenario == Scenario::DynamicSwap) {
    // 320x240 (4:3) left, 640x360 (16:9) right. Canvas/window stay 16:9;
    // Dynamic pillarboxes to the original left. Swap must not retarget either.
    push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);
    sleep_ms(400);
    dump_display_filters();
    toggle_swap();
    dump_display_filters();
  }

  push_quit();
  finished.store(true);
  watchdog.join();
}

VideoCompareConfig make_config(const std::vector<std::string>& files) {
  VideoCompareConfig config;
  config.window_size = std::make_tuple(320, 180);
  config.left.file_name = files[0];

  for (size_t i = 1; i < files.size(); ++i) {
    InputVideo right;
    right.side = Side::Right(i - 1);
    right.side_description = "Right";
    right.file_name = files[i];

    config.right_videos.push_back(right);
  }

  return config;
}

int run_scenario(const Scenario scenario, const std::vector<std::string>& files) {
  std::vector<std::string> resolved = files;
  std::unique_ptr<DumpDirectory> dump_directory;
  std::vector<std::string> seek_sync_files;

  if (scenario == Scenario::StillSeek || scenario == Scenario::StartupStillSeek || scenario == Scenario::SeekSync) {
    for (std::string& file : resolved) {
      file = resolve_path(file);
    }

    if (scenario == Scenario::SeekSync) {
      seek_sync_files = seek_sync_dump_files(resolved);
      dump_directory.reset(new DumpDirectory("vc-seek-sync-"));
      dump_directory->filenames = seek_sync_files;
    } else {
      dump_directory.reset(new DumpDirectory("vc-still-seek-"));
    }
  }

  for (const std::string& file : resolved) {
    if (scenario != Scenario::PipeSeek || file != "pipe:0") {
      require_readable_file(file.c_str());
    }
  }

  prepare_dummy_software_sdl();
  reset_helper_counters();

  VideoCompareConfig config = make_config(resolved);

  const char* expected_seek_info = nullptr;

  if (scenario == Scenario::SeekAutoFps) {
    // Exercise both sides of the player's automatic fps filter.
    config.left.video_filters = "hflip|scale=iw:ih";
    config.right_videos[0].video_filters = "vflip";
    expected_seek_info = "true";
  } else if (scenario == Scenario::SeekShift) {
    if (config.right_videos.size() > 1) {
      // The extra right uses an identity expression which auto cannot assume is safe.
      config.right_videos.back().video_filters = "setpts=PTS";
      config.nearest_frame_seeking = NearestFrameSeeking::Enabled;
    }

    expected_seek_info = "true";
  } else if (scenario == Scenario::Seek) {
    config.nearest_frame_seeking = NearestFrameSeeking::Disabled;
    expected_seek_info = "false (--nearest-frame-seeking false)";
  } else if (scenario == Scenario::StillSeek) {
    config.nearest_frame_seeking = NearestFrameSeeking::Enabled;
    // The startup setting is independent of the still-image check at seek time.
    expected_seek_info = "true";
  } else if (scenario == Scenario::TimeShiftSync) {
    expected_seek_info = "false (time multiplier)";
  } else if (scenario == Scenario::SharedDecoderEof) {
    expected_seek_info = "false (custom filter: fps)";
  } else if (scenario == Scenario::PipeSeek) {
    expected_seek_info = "false (unseekable input)";
  }

  config.verbose = expected_seek_info != nullptr;

  if (scenario == Scenario::SimpleVqa) {
    const auto* worker = std::getenv("PIXVQA_BIN");
    if (!worker) {
      throw std::runtime_error("SimpleVQA requires PIXVQA_BIN");
    }

    config.verbose = true;
    config.frame_buffer_size = 64;
    config.auto_loop_mode = Display::Loop::ForwardOnly;
    config.metrics = metrics::parse({"vmaf,nr"}, {"duration=2.56:cvqa-interval=0.25:threads=4:roi=full"}, {"simplevqa=3:4"}, {worker});
  } else if (scenario == Scenario::MetricWindow) {
    const auto* worker = std::getenv("PIXVQA_BIN");
    const auto* selection = std::getenv("PIXVQA_TEST_METRICS");
    const auto* settings = std::getenv("PIXVQA_TEST_SETTINGS");

    if (!worker || !selection || !settings) {
      throw std::runtime_error("Use tests/qualify_pixvqa.py");
    }

    config.verbose = true;
    config.frame_buffer_size = metric_window_size();
    config.auto_loop_mode = Display::Loop::ForwardOnly;

    if (std::getenv("PIXVQA_TEST_HDR")) {
      config.native_hdr = config.use_10_bpc = true;
      config.hdr_output.mode = hdr_output::Mode::Sdr;

      if (std::getenv("PIXVQA_TEST_EXPOSURE")) {
        config.hdr_output.exposure_ev = 2;
      }

      config.left.tone_mapping_mode = config.right_videos.front().tone_mapping_mode = ToneMapping::Off;
    }

    config.metrics = metrics::parse({selection}, {settings}, {}, {worker});
  } else if (scenario == Scenario::HdrSequenceMetrics || scenario == Scenario::HdrVmaf || scenario == Scenario::HdrPerceptual) {
    const auto* worker = std::getenv("PIXVQA_BIN");
    if (!worker) {
      throw std::runtime_error("HDR sequence requires PIXVQA_BIN");
    }

    config.native_hdr = config.use_10_bpc = config.verbose = true;
    config.hdr_output.mode = hdr_output::Mode::Sdr;
    config.left.tone_mapping_mode = config.right_videos.front().tone_mapping_mode = ToneMapping::Off;

    if (scenario == Scenario::HdrPerceptual) {
      config.frame_buffer_size = 6;
      config.auto_loop_mode = Display::Loop::ForwardOnly;

      if (std::getenv("PIXVQA_TEST_HLG_600")) {
        config.left.hdr.levels.hlg = hdr_color::HlgReference(600);
      }

      const auto* selection = std::getenv("PIXVQA_TEST_METRICS");
      const auto* options = std::getenv("PIXVQA_TEST_SETTINGS");
      const std::string metrics_list = selection ? selection : "cvvdp";

      std::vector<std::string> ranges;

      if (metrics_list.find("cvvdp") != std::string::npos) {
        ranges.push_back("cvvdp=2:10");
      }

      config.metrics = metrics::parse({metrics_list}, {"duration=0.2:threads=4:roi=full", options ? options : "device=auto"}, ranges, {worker});
    } else if (scenario == Scenario::HdrVmaf) {
      config.frame_buffer_size = 6;
      config.auto_loop_mode = Display::Loop::ForwardOnly;

      // Exactly two pictures per CVQA interval at either rate.
      const bool nr = std::getenv("PIXVQA_TEST_CVQA") != nullptr;
      std::string opts = vmaf_uhd() ? "duration=0.1:threads=4" : "duration=0.2:threads=4";

      if (nr) {
        opts += vmaf_uhd() ? ":cvqa-interval=0.033333" : ":cvqa-interval=0.066667";
      }

      config.metrics = metrics::parse({nr ? "vmaf,cvqa-hdr-nr" : "vmaf"}, {opts}, {}, {worker});
    } else {
      config.frame_buffer_size = 50;

      const bool nr = std::getenv("PIXVQA_TEST_CVQA") != nullptr;
      const std::vector<std::string> bounds = nr ? std::vector<std::string>{"cvqa-hdr-nr=7:8"} : std::vector<std::string>{};

      config.metrics = metrics::parse({nr ? "pu21-psnr,nr" : "pu21-psnr"}, {nr ? "duration=1.6:cvqa-interval=0.25:threads=4" : "duration=1.6:threads=4"}, bounds, {worker});
    }
  } else if (scenario == Scenario::HdrFrameMetrics) {
    const auto* worker = std::getenv("PIXVQA_BIN");
    if (!worker) {
      throw std::runtime_error("hdr-frame-metrics requires PIXVQA_BIN");
    }

    config.native_hdr = config.use_10_bpc = config.verbose = true;
    config.hdr_output.mode = hdr_output::Mode::Sdr;
    config.left.tone_mapping_mode = config.right_videos.front().tone_mapping_mode = ToneMapping::Off;
    config.left.hdr.levels.hlg = hdr_color::HlgReference(600);
    config.left.hdr.gain = 2;

    const bool nr = std::getenv("PIXVQA_TEST_CVQA") != nullptr;
    config.metrics = metrics::parse({nr ? "pu21,psnr,nr" : "pu21,psnr"}, {"roi=full:preload=on"}, {}, {worker});
  } else if (scenario == Scenario::FrameMetrics) {
    if (const char* worker = std::getenv("PIXVQA_BIN")) {
      config.metrics = metrics::parse({"builtin,psnr"}, {"roi=full"}, {}, {worker});
    }
  }

  if (config.metrics.external() && std::getenv("PIXVQA_TEST_EXPORT")) {
    config.metrics.export_format = metrics::Export::Both;
  }

  if (scenario == Scenario::SeekPrecision) {
    config.window_size = std::make_tuple(1000, 562);
  }

  if (scenario == Scenario::HighDpiInput) {
    config.high_dpi_allowed = true;

    // The requested dimensions refer to physical pixels in high-DPI mode.
    config.window_size = std::make_tuple(640, 360);
  }

  if (scenario == Scenario::SeekShift) {
    config.time_shift.offset_ms = 200;
  }

  const char* shift_env = std::getenv("KEYFRAME_NAV_SHIFT_MS");

  if (shift_env != nullptr && shift_env[0] != '\0') {
    config.time_shift.offset_ms = std::strtol(shift_env, nullptr, 10);
  }

  if (scenario == Scenario::SyncMismatch || scenario == Scenario::SeekShift || scenario == Scenario::MultiRightSync || scenario == Scenario::CropCopy || scenario == Scenario::InteractiveCrop) {
    // Auto fps= would otherwise lift 25 fps to 30 and hide the sync path.
    // crop-copy also wants a clean Shift+X chain so crop= is the only extra filter.
    config.disable_auto_filters = true;
  }

  if (scenario == Scenario::QuantizedSync && std::getenv("HALF_RATE_RIGHTS")) {
    config.time_shift.multiplier = AVRational{1, 2};
    config.disable_auto_filters = true;
  }

  if (scenario == Scenario::MixedRateKeyframes || scenario == Scenario::ShiftAcrossTab) {
    config.disable_auto_filters = true;
  }

  if (scenario == Scenario::EmptyCrop) {
    // A seek to the displayed time succeeds, but all subsequent frames are filtered out.
    config.left.video_filters = config.right_videos[0].video_filters = "select='lt(t,0.5)',setpts=PTS+1/TB";
  }

  if (scenario == Scenario::TimeShiftSync) {
    config.time_shift.multiplier = AVRational{2, 1};
    config.time_shift.offset_ms = -80;
  }

  if (scenario == Scenario::SharedDecoderEof) {
    config.right_videos[0].video_filters = "fps=25";
  }

  if (scenario == Scenario::VfrLoop) {
    config.disable_auto_filters = true;
    config.left.video_filters = config.right_videos[0].video_filters = "setpts='if(lt(N,7),N,N+50)/(25*TB)'";
    config.frame_buffer_size = 8;
    config.auto_loop_mode = Display::Loop::ForwardOnly;
  }

#ifdef TEST_WRAP_SEEK
  if (captures_pictures(scenario)) {
    config.display_mode = Display::Mode::HStack;
    config.window_size = std::make_tuple(640, 180);
    config.disable_auto_filters = true;

    if (scenario == Scenario::PicturesFiltered) {
      config.right_videos[0].video_filters = "fps=200";
    } else if (scenario == Scenario::PicturesDifference) {
      // The right side displays the difference against black, so even when
      // its input stays put the bars must track every left-side picture.
      config.start_in_subtraction_mode = true;
    }
  }

  if (scenario == Scenario::FpsCatchup) {
    config.right_videos[0].video_filters = "fps=200";
    slow_fps_test = true;
  }

  if (scenario == Scenario::FailedUndo || scenario == Scenario::FailedRestore) {
    config.use_10_bpc = true;
    fail_restore = scenario == Scenario::FailedRestore;
  }
#endif

  if (scenario == Scenario::UnequalDurationLoop) {
    config.auto_loop_mode = Display::Loop::ForwardOnly;
    config.frame_buffer_size = 50;
  }

  if (scenario == Scenario::InteractiveCrop) {
    config.left.video_filters = "scale=160:90";
    config.right_videos[0].video_filters = "hflip";
  }

  if (scenario == Scenario::DynamicSwap) {
    // Keep pre-canvas sizes at 320x240 and 640x360. Dynamic letterboxes from the left DAR.
    config.disable_auto_filters = true;
    config.aspect_view_mode = Display::AspectViewMode::Dynamic;
  }

  if (scenario == Scenario::BufferForwardOnly || scenario == Scenario::BufferPingPong) {
    // 3 slots: newest / middle / oldest. Smallest history that still has
    // an interior frame plus both endpoints for wrap and bounce.
    config.frame_buffer_size = 3;
  }

  IntegrationStdoutCapture integration_stdout;
  std::vector<size_t> official_display_dump_indices;

  g_crop_copy_checkpoint.failed.store(false);

  {
    std::lock_guard<std::mutex> lock(g_crop_copy_checkpoint.message_mutex);
    g_crop_copy_checkpoint.message.clear();
  }

  if (scenario == Scenario::CropCopy) {
    g_integration_stdout_capture = &integration_stdout;
    g_official_display_dump_indices = &official_display_dump_indices;
  }

  std::streambuf* const old_out = std::cout.rdbuf(&integration_stdout.stream_buf);

  std::atomic<bool> finished{false};
  std::thread helper;
  SyncPlaybackTiming timing;

  int exit_code = EXIT_SUCCESS;
  std::vector<playback_keyframe::KeyframeNavigationLandingObservation> keyframe_landing_observations;
  playback_keyframe::KeyframeNavigationLandingObserver keyframe_landing_observer;

  if (scenario == Scenario::StartupKeyframe || scenario == Scenario::MixedRateKeyframes || scenario == Scenario::KeyframeNavigationUnionTimeShift || scenario == Scenario::KeyframeNavigationEof ||
      scenario == Scenario::KeyframeNavigationEofRecovery) {
    keyframe_landing_observer = [&keyframe_landing_observations](const playback_keyframe::KeyframeNavigationLandingObservation& observation) { keyframe_landing_observations.push_back(observation); };
  }

  try {
    VideoCompare video_compare(config, keyframe_landing_observer);

    if (SyncPlaybackTiming::applies_to(scenario)) {
      // SDL simulates VSync with sleeps on the dummy renderer. Late wakeups
      // on each catch-up frame can throttle the 60/30/25 fps comparison.
      SDL_Window* window = SDL_GetWindowFromID(first_sdl_window_id());
      SDL_Renderer* renderer = window != nullptr ? SDL_GetRenderer(window) : nullptr;

      if (renderer == nullptr || !SDL_SetRenderVSync(renderer, 0)) {
        throw std::runtime_error(std::string("Cannot disable simulated VSync for sync playback test: ") + SDL_GetError());
      }
    }

    if (scenario == Scenario::StartupKeyframe || scenario == Scenario::StartupForwardSeek || scenario == Scenario::StartupStillSeek) {
      // Process pause and seek before the first normal frame fetch, independent of startup speed.
      push_keydown(SDLK_SPACE, SDL_SCANCODE_SPACE, 0);

      if (scenario == Scenario::StartupKeyframe) {
        push_relative_seek(-1);
      } else {
        push_relative_seek(1);
        push_relative_seek(1);
      }
    }

#ifdef TEST_WRAP_SEEK
    if (captures_pictures(scenario)) {
      push_keydown(SDLK_3, SDL_SCANCODE_3, 0);  // Hide the HUD over the markers.
      capture_pictures = true;
    }
#endif

    if (scenario == Scenario::HighDpiInput) {
      // SDL_RenderSetLogicalSize() rewrites mouse events into drawable pixel
      // coordinates. Display's input path expects window coordinates instead.
      SDL_Window* window = SDL_GetWindowFromID(first_sdl_window_id());
      SDL_Renderer* renderer = window != nullptr ? SDL_GetRenderer(window) : nullptr;

      if (renderer == nullptr || (SDL_GetWindowFlags(window) & SDL_WINDOW_HIGH_PIXEL_DENSITY) == 0) {
        throw std::runtime_error("High-DPI test window or renderer unavailable");
      }

      int output_w = 0;
      int output_h = 0;

      // The dummy renderer has a 1:1 pixel density; -d must not halve it.
      if (!SDL_GetCurrentRenderOutputSize(renderer, &output_w, &output_h) || output_w != 640 || output_h != 360) {
        throw std::runtime_error("Unexpected initial high-DPI renderer output size");
      }

      int logical_w = -1;
      int logical_h = -1;

      SDL_RendererLogicalPresentation logical_mode = SDL_LOGICAL_PRESENTATION_DISABLED;
      SDL_GetRenderLogicalPresentation(renderer, &logical_w, &logical_h, &logical_mode);

      if (logical_w != 0 || logical_h != 0 || logical_mode != SDL_LOGICAL_PRESENTATION_DISABLED) {
        throw std::runtime_error("Renderer logical sizing would scale mouse events twice on high-DPI displays");
      }
    }

    const Uint32 window_id = scenario == Scenario::EventInjection ? first_sdl_window_id() : 0;

    timing.started = SyncPlaybackTiming::Clock::now();

    helper = std::thread([&, scenario, window_id]() {
      run_event_script(scenario, window_id, finished, integration_stdout, seek_sync_files, timing);
      SDL_CleanupTLS();
    });

    video_compare();
  } catch (const std::exception& exception) {
    finished.store(true);
    push_quit();
    std::cout.rdbuf(old_out);

    g_integration_stdout_capture = nullptr;
    g_official_display_dump_indices = nullptr;

    if (helper.joinable()) {
      helper.join();
    }

    if (scenario == Scenario::EmptyCrop && std::string(exception.what()) == "Unable to rebuild frame for LEFT") {
      std::puts("PASS empty-crop rejected an old frame after a successful seek");
      return EXIT_SUCCESS;
    }

#ifdef TEST_WRAP_SEEK
    if (scenario == Scenario::FailedRestore && std::string(exception.what()).find("Unable to restore playback position for ") == 0) {
      std::printf("PASS failed restore stopped playback with a diagnostic\n");
      return EXIT_SUCCESS;
    }
#endif

    std::fprintf(stderr, "FAIL VideoCompare threw: %s\n", exception.what());

    return EXIT_FAILURE;
  }

  std::cout.rdbuf(old_out);
  g_integration_stdout_capture = nullptr;
  g_official_display_dump_indices = nullptr;

  if (helper.joinable()) {
    helper.join();
  }

  const std::string output = integration_stdout.snapshot();
  std::cout << output << std::flush;

  const std::string label = "Nearest-frame seeking: ";
  const auto pos = output.find(label);

  if (expected_seek_info) {
    const bool in_display_info = output.find("Main program version:") < pos && pos < output.find("SDL version:");

    if (!in_display_info || pos != output.rfind(label) || output.find(label + expected_seek_info + "\n") != pos) {
      std::fprintf(stderr, "FAIL expected nearest-frame seeking once in display info (%s)\n", expected_seek_info);
      return EXIT_FAILURE;
    }
  } else if (!config.verbose && pos != std::string::npos) {
    std::fprintf(stderr, "FAIL unexpected nearest-frame seeking output in quiet mode\n");
    return EXIT_FAILURE;
  }

#ifdef TEST_WRAP_SEEK
  if (scenario == Scenario::MetricWindow && presentations.size() > 1) {
    std::vector<Uint64> intervals;

    for (size_t i = 1; i < presentations.size(); ++i) {
      intervals.push_back(presentations[i] - presentations[i - 1]);
    }

    std::sort(intervals.begin(), intervals.end());
    std::fprintf(stderr, "metrics-window present %zu intervals, p95 %.3f ms\n", intervals.size(), intervals[(95 * intervals.size() + 99) / 100 - 1] / 1e6);
  }
#endif

  if (scenario == Scenario::SimpleVqa) {
    for (const char* token : {
             "mode=buffer pairs=64 ",
             "mode=capture pairs=64 ",
             "basis=window pooling=mean-fp32 sampling=fixed window=32 step=32 offset=0 intervals=2 tail-frames=0",

             "sample metric=simplevqa side=left index=0 pts-us=0 ",
             "sample metric=simplevqa side=right index=32 pts-us=1280000 ",

             "samples=2 excluded=0",
             " estimated-mos=",
             " mos-version=",
         }) {
      if (output.find(token) == std::string::npos) {
        std::fprintf(stderr, "FAIL missing SimpleVQA result %s\n", token);
        exit_code = EXIT_FAILURE;
      }
    }

#ifdef TEST_WRAP_SEEK
    if (!saw_mos_comparison) {
      std::fprintf(stderr, "FAIL missing or clipped CVQA MOS and SimpleVQA comparison\n");
      exit_code = EXIT_FAILURE;
    }
#endif
  } else if (scenario == Scenario::HdrPerceptual) {
    const auto* selected = std::getenv("PIXVQA_TEST_METRICS");
    const std::string metrics_list = selected ? selected : "cvvdp";
    std::vector<const char*> expected{"PixVQA #1 ", "PixVQA #2 ", "PixVQA #3 ", "mode=buffer pairs=6 ", "mode=capture "};

    if (metrics_list.find("cvvdp") != std::string::npos) {
      expected.insert(expected.end(), {"cvvdp-display=standard_hdr_", "basis=jod-equivalent pooling=cvvdp-jod", "sample metric=cvvdp side=pair index=5 "});
    }

    if (metrics_list.find("cambi") != std::string::npos) {
      expected.insert(expected.end(), {"input=limited-luma10", "basis=per-frame pooling=mean", "sample metric=cambi side="});
    }

    for (const auto* token : expected) {
      if (output.find(token) == std::string::npos) {
        std::fprintf(stderr, "FAIL missing HDR metric result %s\n", token);
        exit_code = EXIT_FAILURE;
      }
    }
  } else if (scenario == Scenario::HdrVmaf) {
    // Independent limited 420p10 reconstruction scored by the pinned
    // libvmaf CLI. A fresh one-frame flush differs from index zero.
    struct Expected {
      const char* model;
      int fps;
      double single, mean, qcs, scores[6];
    };

    const Expected hd{"hdr_vmaf_v1.1.8_3d0h", 30, 80.007124, 98.506601, 95.022002, {98.553626, 98.521884, 98.457450, 98.417405, 98.478731, 98.610508}};
    const Expected uhd{"hdr_vmaf_v1.1.8_hfr_1d5h_2160", 60, 69.146486, 72.539859, 15.993619, {88.139546, 77.789794, 72.859175, 68.967561, 65.241576, 62.241500}};

    const auto& expected = vmaf_uhd() ? uhd : hd;

    const auto pts = [&](int i) { return std::to_string((i * 1000 + expected.fps / 2) / expected.fps * 1000); };

    const auto worst = std::min_element(expected.scores, expected.scores + 6) - expected.scores;
    const auto worst_record = "worst-index=" + std::to_string(worst) + " worst-pts-us=" + pts(worst);

    const auto near_value = [](const std::string& line, const std::string& field, double expected) {
      const auto pos = line.find(field);

      return pos != std::string::npos && std::abs(std::stod(line.substr(pos + field.size())) - expected) < 1e-4;
    };

    const auto valid = [&](int id) {
      const auto at = output.find("PixVQA #" + std::to_string(id) + " reference=");
      if (at == std::string::npos) {
        return false;
      }

      const auto result = output.substr(at, output.find("PixVQA #", at + 1) - at);
      const auto header = result.substr(0, result.find('\n'));

      if (header.find(std::string("vmaf-id=") + expected.model + " ") == std::string::npos || header.find("vmaf-color-ref=limited:bt2020:pq:bt2020nc") == std::string::npos ||
          header.find("vmaf-color-dist=limited:bt2020:pq:bt2020nc") == std::string::npos || header.find("vmaf-fps-num=" + std::to_string(expected.fps) + " ") == std::string::npos) {
        return false;
      }

      if (id == 1) {
        return header.find("single-frame estimate") != std::string::npos && near_value(header, " vmaf=", expected.single);
      }

      if (header.find(id == 2 ? "mode=buffer pairs=6 " : "mode=capture pairs=6 ") == std::string::npos || header.find("start-us=0 ") == std::string::npos || (id == 3 && header.find("coverage=complete") == std::string::npos) ||
          result.find("samples=6 excluded=0") == std::string::npos || result.find(worst_record) == std::string::npos || !near_value(result, "  vmaf=", expected.mean) || !near_value(result, "QCS=", expected.qcs)) {
        return false;
      }

      for (int i = 0; i < 6; ++i) {
        const auto sample = result.find("sample metric=vmaf side=pair index=" + std::to_string(i) + " pts-us=" + pts(i) + " ");

        if (sample == std::string::npos || !near_value(result.substr(sample, result.find('\n', sample) - sample), " value=", expected.scores[i])) {
          return false;
        }
      }

      return true;
    };

    if (!valid(1) || !valid(2) || !valid(3)) {
      std::fprintf(stderr, "FAIL HDR VMAF frame estimate, delayed samples, pooling or QCS\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS HDR VMAF frame, buffer and timed capture\n");
    }
  } else if (scenario == Scenario::HdrSequenceMetrics) {
    const auto valid = [&](int id, const std::string& coverage, int count, int intervals, bool swapped) {
      const auto pos = output.find("PixVQA #" + std::to_string(id) + " reference=" + (swapped ? "right-1[" : "left["));
      if (pos == std::string::npos) {
        return false;
      }

      const auto result = output.substr(pos, output.find("PixVQA #", pos + 1) - pos);
      const auto header = result.substr(0, result.find('\n'));

      if (header.find(coverage) == std::string::npos || header.find("pairs=" + std::to_string(count) + " ") == std::string::npos || header.find("fps=30/1 start-us=" + std::string(swapped ? "533000" : "0") + " ") == std::string::npos ||
          result.find("pu21-psnr=") == std::string::npos || result.find("samples=" + std::to_string(count) + " excluded=0") == std::string::npos || result.find("QCS=unavailable") != std::string::npos ||
          result.find("QCS=") == std::string::npos) {
        return false;
      }

      if (!std::getenv("PIXVQA_TEST_CVQA")) {
        return true;
      }

      if (result.find("step=8 offset=4 intervals=" + std::to_string(intervals) + " tail-frames=" + std::to_string(count % 8) + " spacing-s=0.266666667") == std::string::npos) {
        return false;
      }

      // The pinned file adapter on the independently rendered RGB8 PQ
      // fixture gives these calibrated values. Pooling raw outputs and
      // then calibrating gives a different result from QCS on the trace.
      for (const auto& side : {std::string("left"), std::string("right")}) {
        const bool hlg = (side == "left") != swapped;
        const auto key = "cvqa-hdr-nr[" + side + "]=";

        const auto at = result.find(key);
        if (at == std::string::npos) {
          return false;
        }

        const auto summary = result.substr(at, result.find('\n', at) - at);
        const auto qcs = summary.find("QCS=");

        if (summary.find(hlg ? "effective=pq (HLG → PQ, 1000 nits)" : "effective=pq basis=sampled") == std::string::npos || summary.find("samples=" + std::to_string(intervals) + " excluded=0") == std::string::npos ||
            summary.find(hlg ? "worst-index=12 " : "worst-index=4 ") == std::string::npos || summary.find("bounds=7:8") == std::string::npos || qcs == std::string::npos ||
            std::abs(std::stod(summary.substr(key.size())) - (hlg ? 7.78863934 : 7.85103725)) > 1e-4 || std::abs(std::stod(summary.substr(qcs + 4)) - (hlg ? 78.83541032 : 85.10372518)) > 0.001) {
          return false;
        }

        for (int k = 0; k < intervals; ++k) {
          const auto sample = result.find("sample metric=cvqa-hdr-nr side=" + side + " index=" + std::to_string(4 + 8 * k) + " ");
          if (sample == std::string::npos) {
            return false;
          }

          const auto value = result.find(" value=", sample);
          if (value >= result.find('\n', sample) || std::abs(std::stod(result.substr(value + 7)) - (hlg && (k & 1) ? 7.72567095 : 7.85103725)) > 1e-4) {
            return false;
          }
        }
      }

      return true;
    };

#ifdef TEST_WRAP_SEEK
    if (!saw_capture_hint) {
      std::fprintf(stderr, "FAIL missing or clipped capture controls\n");
      exit_code = EXIT_FAILURE;
    }
#endif

    if (!valid(1, "coverage=complete", 48, 6, false) || !valid(2, "mode=buffer", 50, 6, false) || !valid(3, "coverage=partial-eof", 34, 4, true)) {
      std::fprintf(stderr, "FAIL HLG sequence timing, pooling, QCS or side attribution\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS HLG buffer, streamed capture, partial EOF and QCS%s\n", std::getenv("PIXVQA_TEST_CVQA") ? " including CVQA-HDR-NR" : "");
    }
  } else if (scenario == Scenario::HdrFrameMetrics) {
    // Independent 600-nit calculation: gain 2 takes HLG 49151 to 57015
    // (275.8923 cd/m²). PQ 38060 is 203.1350 cd/m².
    const auto valid = [&](const std::string& prefix, const std::string& transfer) {
      const auto pos = output.find(prefix);
      if (pos == std::string::npos) {
        return false;
      }

      const auto line = output.substr(pos, output.find('\n', pos) - pos);
      const auto psnr = line.find("pu21-psnr=");

      if (std::getenv("PIXVQA_TEST_CVQA")) {
        // Independent PQ encodings of the post-gain HLG and native PQ
        // fixtures are 40171 and 38060. The pinned CPU file adapter on
        // lossless full-range RGB8 codes 156 and 148 supplies the goldens.
        const auto check_nr = [&](const std::string& side, bool hlg) {
          const std::string key = "cvqa-hdr-nr[" + side + "]=";
          auto score = line.find(key);
          if (score == std::string::npos) {
            return false;
          }

          score += key.size();

          const auto label = hlg ? "effective=pq (HLG → PQ, 600 nits) (single-frame estimate)" : "effective=pq (single-frame estimate)";

          return line.find(label, score) < line.find(" cvqa-hdr-nr[", score) && std::abs(std::stod(line.substr(score)) - (hlg ? 7.87375509 : 7.85103728)) < 0.0001;
        };

        if (!check_nr("left", transfer == "ref-color=hlg") || !check_nr("right", transfer == "ref-color=pq")) {
          return false;
        }
      }

      return line.find(transfer) != std::string::npos && line.find("hlg(600nits") != std::string::npos && line.find("color=bt2020:rgb:full:16:full:16") != std::string::npos &&
             line.find("psnr=unavailable(different-sample-domains)") != std::string::npos && line.find("pu21-ssim=") != std::string::npos && line.find("pu21-msssim=") != std::string::npos && psnr != std::string::npos &&
             std::abs(std::stod(line.substr(psnr + 10)) - 21.57236709) < 0.0001;
    };

    if (!valid("PixVQA #1 reference=left[", "ref-color=hlg") || !valid("PixVQA #2 reference=right-1[", "ref-color=pq")) {
      std::fprintf(stderr, "FAIL HDR frame metrics or gain applied twice\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS HLG/PQ playback, gain, exposure and swap\n");
    }
  } else if (scenario == Scenario::FrameMetrics) {
    const bool external = std::getenv("PIXVQA_BIN") != nullptr;
    const auto first = output.find("PixVQA: [");

    const auto second = first == std::string::npos ? first : output.find("PixVQA: [", first + 1);

    if (output.find("Metrics: [") == std::string::npos || (!external && output.find("PixVQA") != std::string::npos) ||
        (external && (second == std::string::npos || output.find("] PSNR(", first) >= second || output.find("[swapped] PSNR(") < second || output.find("[swapped] PSNR(") == std::string::npos ||
                      output.find("reference=") != std::string::npos || output.find("PixVQA #") != std::string::npos))) {
      std::fprintf(stderr, "FAIL frame metrics on paused pair\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS %s metrics on paused pair\n", external ? "built-in and PixVQA" : "default");
    }
  } else if (scenario == Scenario::HighDpiInput) {
    std::printf("PASS high-DPI input retains unscaled SDL window mouse coordinates\n");
  } else if (scenario == Scenario::EventInjection) {
    if (events_pushed.load() < 5 || output.find("Video texture filter set to 'BILINEAR'") == std::string::npos || output.find("Video texture filter set to 'NEAREST NEIGHBOR'") == std::string::npos) {
      std::fprintf(stderr, "FAIL render-reset event injection was incomplete\n");
      exit_code = EXIT_FAILURE;
    }

    if (output.find("Active right video: 2/2") == std::string::npos) {
      std::fprintf(stderr, "FAIL injected Tab did not produce 'Active right video: 2/2'\n");
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS injected Tab switched active right to 2/2\n");
    }
  } else if (scenario == Scenario::Seek) {
    const std::vector<double> times = copied_positions(output);

    if (times.size() != 6 || !pts_near(times[5], 1.760)) {
      print_pts_sequence("FAIL seek expected six timestamps ending at 1.760 with nearest-frame seeking disabled: ", times);
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    } else {
      const double forward = times[1] - times[0];
      const double backward = times[1] - times[2];
      const double eof_drift = std::fabs(times[4] - times[3]);

      std::printf("seek timestamps: before=%.3f after+1s=%.3f after-1s=%.3f pre_eof=%.3f after_eof_fail=%.3f\n", times[0], times[1], times[2], times[3], times[4]);

      // Intra mpeg4 should land near ±1s. Allow decoder/PTS slack without
      // accepting a no-op (identical timestamps).
      if (forward < 0.40 || forward > 1.75) {
        std::fprintf(stderr, "FAIL forward seek delta %.3f not in [0.40, 1.75]\n", forward);
        exit_code = EXIT_FAILURE;
      } else if (backward < 0.40 || backward > 1.75) {
        std::fprintf(stderr, "FAIL backward seek delta %.3f not in [0.40, 1.75]\n", backward);
        exit_code = EXIT_FAILURE;
      } else if (eof_drift > 0.25) {
        std::fprintf(stderr, "FAIL forward seek past EOF drift %.3f exceeds 0.25s (%.3f vs %.3f)\n", eof_drift, times[4], times[3]);
        exit_code = EXIT_FAILURE;
      } else if (times[3] < 2.5) {
        std::fprintf(stderr, "FAIL seek past EOF precondition: pre-EOF PTS %.3f too early\n", times[3]);
        exit_code = EXIT_FAILURE;
      } else {
        std::printf("PASS keyboard seek moved presented PTS forward then backward\n");
        std::printf("PASS ordinary forward seek past EOF kept displayed PTS stable (drift=%.3f)\n", eof_drift);
      }
    }
  } else if (scenario == Scenario::SeekSync) {
    const std::vector<double> times = copied_positions(output);

    if (watchdog_fired.load() || times.size() != seek_sync_count) {
      std::fprintf(stderr, "FAIL seek-sync expected %zu checkpoints, got %zu\n", seek_sync_count, times.size());
      exit_code = EXIT_FAILURE;
    } else {
      int previous = -1;

      for (size_t i = 0; i < seek_sync_count; ++i) {
        const auto& action = seek_sync_actions[i];

        const int left = read_seek_sync_marker(seek_sync_files[3 * i]);
        const int right = read_seek_sync_marker(seek_sync_files[3 * i + 1]);

        std::printf("seek-sync checkpoint %zu: PTS=%.3f left=%d right=%d\n", i + 1, times[i], left, right);

        // Relative seeks can still snap to GOP boundaries.
        const bool exact_step = action.key == SDLK_D || action.key == SDLK_PAGEUP;
        const bool moved = previous < 0 || (exact_step ? left == previous + action.direction : (left - previous) * action.direction > 0);
        const bool within_target = action.expected_picture < 0 || left == action.expected_picture;

        if (left != right || std::fabs(left / 25.0 - times[i]) > 0.005 || !moved || !within_target) {
          std::fprintf(stderr, "FAIL seek-sync checkpoint %zu: picture, timestamp or seek movement mismatch\n", i + 1);
          exit_code = EXIT_FAILURE;
        }

        previous = left;
      }

      if (exit_code == EXIT_SUCCESS) {
        std::printf("PASS seek-sync independently encoded inputs remained picture-aligned after all seeks\n");
      }
    }
  } else if (scenario == Scenario::StillSeek || scenario == Scenario::StartupStillSeek) {
    // A still seek often lands on the same PTS, so clipboard deltas are not
    // used as proof. F after the seek proves the post-seek stills were still
    // presentable (frames in the display buffer, refresh + PNG write succeeded).
    // It does not prove pixel-perfect equality or that PTS moved.
    const char* saved = "Saved screenshot_1_0001.png, screenshot_2_0001.png and screenshot_1_screenshot_2_osd_0001.png";

    const char* dumps[] = {"screenshot_1_0001.png", "screenshot_2_0001.png", "screenshot_1_screenshot_2_osd_0001.png"};

    if (output.find(saved) == std::string::npos) {
      std::fprintf(stderr, "FAIL %s did not save post-seek PNGs\n", scenario_name(scenario));
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    } else {
      bool all_present = true;

      for (const char* dump : dumps) {
        if (!file_is_non_empty(dump)) {
          std::fprintf(stderr, "FAIL %s dump missing or empty: %s\n", scenario_name(scenario), dump);
          all_present = false;
        }
      }

      if (all_present) {
        std::printf("PASS %s saved both stills and the displayed comparison after seeking\n", scenario_name(scenario));
      } else {
        exit_code = EXIT_FAILURE;
      }
    }
  } else if (scenario == Scenario::ClipboardSeek) {
    if (std::fabs(parse_timestamp_for_seek_seconds("5.208") - 5.2085) > 1e-9 || std::fabs(parse_timestamp_for_seek_seconds("00:00:05.208333") - 5.208333) > 1e-9 || std::fabs(parse_timestamp_for_seek_seconds("00:00:05") - 5.0) > 1e-9) {
      std::fprintf(stderr, "FAIL timestamp seek precision adjustment\n");
      exit_code = EXIT_FAILURE;
    }

    const std::vector<double> times = copied_positions(output);

    if (times.size() != 3 || !pts_near(times[0], 5.208333) || !pts_near(times[1], 5.208333) || times[2] != 0.0) {
      std::fprintf(stderr, "FAIL clipboard paste expected 5.208, 5.208 and 0 (got %zu samples)\n", times.size());
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS clipboard paste 5.208 and 5.208333 both landed at %.3f\n", times[0]);
    }
  } else if (scenario == Scenario::SyncMismatch || scenario == Scenario::SeekAutoFps || scenario == Scenario::SeekPrecision || scenario == Scenario::SeekShift) {
    const std::vector<double> times = copied_positions(output);

    // Each sample swaps the display, alternating L/R and R/L.
    std::vector<double> expected;

    const double offset = config.time_shift.offset_ms / 1000.0;

    if (scenario == Scenario::SeekShift) {
      // Native 25/30 fps, +/-200 ms.
      // Click L/R, paste R/L, + L/R, - R/L, step L/R, first R/L, last L/R.
      expected = {1.200, 1.167 + offset, 0.967 + offset, 1.000, 1.000, 1.000 + offset, 0.967 + offset, 1.000, 1.040, 1.033 + offset};

      if (offset > 0) {
        expected.insert(expected.end(), {0.200, 0.000, 1.760, 1.967});
      } else {
        expected.insert(expected.end(), {0.000, 0.200, 1.960, 1.767});
      }
    } else if (scenario == Scenario::SeekAutoFps) {
      expected = {0.367, 0.367 + offset, 1.117 + offset, 1.117, 1.133, 1.133 + offset, 1.017 + offset, 1.017};
    } else if (scenario == Scenario::SeekPrecision) {
      expected = {0.417, 0.417 + offset, 1.083 + offset, 1.083, 1.125, 1.125 + offset, 1.542 + offset, 1.125, 1.083, 1.500 + offset};
    } else if (av_cmp_q(Demuxer(LEFT, "", files[0], nullptr, nullptr).guess_frame_rate(), AVRational{24, 1}) == 0) {
      expected = {1.792, 1.752, 1.001, 1.000, 1.042, 1.043, 0.000, 0.042};
    } else {
      expected = {1.200, 1.167, 0.967, 1.000, 1.040, 1.033, 0.033, 0.040};
    }

    if (times.size() != expected.size() + 1 || !std::equal(expected.begin(), expected.end(), times.begin() + 1, [](double a, double b) { return std::fabs(a - b) < 0.0011; })) {
      print_pts_sequence("FAIL timestamps after playback, click, paste and step: ", times);
      exit_code = EXIT_FAILURE;
    } else if (times[0] < 0.40 || times[0] > 2.20) {
      std::fprintf(stderr, "FAIL %s copied PTS %.3f not in [0.40, 2.20]\n", scenario_name(scenario), times[0]);
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS %s playback, absolute seeks and single step\n", scenario_name(scenario));
    }
  } else if (scenario == Scenario::MixedRateKeyframes) {
    // Consecutive union keyframes can share the same displayed left picture.
    std::vector<double> times;

    if (keyframe_landing_observations.size() != 3 || !append_verified_union_landings(times, keyframe_landing_observations) || !(times[0] < times[1] && times[1] < times[2])) {
      std::fprintf(stderr, "FAIL mixed-rate-keyframes expected three advancing landings, got %zu\n", keyframe_landing_observations.size());
      exit_code = EXIT_FAILURE;
    }
  } else if (scenario == Scenario::ShiftAcrossTab) {
    // +1 at 25 fps means +40 ms. The nearest 60 fps picture is at 1.033 s.
    const auto times = copied_positions(output);

    if (times.size() != 2 || !pts_near(times[0], 1.033) || !pts_near(times[1], 1.040)) {
      std::fprintf(stderr, "FAIL shift-across-tab expected a 40 ms shift on both rights after seeking\n");
      exit_code = EXIT_FAILURE;
    }
  } else if (scenario == Scenario::PipeSeek) {
    const auto times = copied_positions(output);
    const auto filters = parse_display_filters(output);

    if (times.size() != 5 || times[0] != times[1] || !pts_near(times[2], times[0] - 0.040) || !pts_near(times[3], times[0] + 0.040) || times[4] <= times[3] || filters.size() != 1 || filters[0].left.find("crop=") != std::string::npos ||
        filters[0].right.find("crop=") != std::string::npos) {
      std::fprintf(stderr, "FAIL pipe-seek expected unchanged filters, buffered navigation, a single step and resumed playback\n%s\n", output.c_str());
      exit_code = EXIT_FAILURE;
    }

#ifdef TEST_WRAP_SEEK
    if (seek_calls.load() != 0 || !saw_seek_warning) {
      std::fprintf(stderr, "FAIL pipe-seek expected a visible, unclipped HUD warning and no demuxer seek\n");
      exit_code = EXIT_FAILURE;
    }
#endif
  } else if (scenario == Scenario::EmptyCrop) {
    std::fprintf(stderr, "FAIL empty-crop retained a frame from the previous canvas\n");
    exit_code = EXIT_FAILURE;
  } else if (scenario == Scenario::QuantizedSync) {
#ifdef TEST_WRAP_SEEK
    // Watch every clock change. Checking only the last label misses oscillation.
    if (config.time_shift.multiplier.den == 2 && (hud_speed.empty() || max_clock_error_30fps > 0.01)) {
      std::fprintf(stderr, "FAIL scaled comparison clock drifted from 30 fps by %.3f fps\n", max_clock_error_30fps);
      exit_code = EXIT_FAILURE;
    }
#endif

    // The clips have the same comparison cadence, even when their timestamp precision differs.
    const auto times = copied_positions(output);
    const double fps = av_q2d(Demuxer(Side::Left(), "", files[0], nullptr, nullptr).guess_frame_rate());

    // With a positive shift the left lands at zero. At an exact midpoint either neighbour is valid.
    // Clipboard timestamps are in the source timeline, even for slowed rights.
    const double right_fps = fps / av_q2d(config.time_shift.multiplier);
    const double shift_frames = config.time_shift.offset_ms * fps / 1000.0;

    const bool check_target = shift_frames > 0 && std::fabs(shift_frames - std::round(shift_frames)) < 0.5;

    if (fps <= 0 || times.size() != 7 || !timing.check(times[0]) || std::fabs(times[2] - times[3]) > 0.0011 || (check_target && std::fabs(times[2] - std::round(shift_frames) / right_fps) > 0.0011) ||
        std::fabs(times[4] - times[1] - 5.0 / fps) > 0.002 || std::fabs(times[5] - times[6]) > 0.002 || std::fabs(times[5] - times[3] - 5.0 / right_fps) > 0.002 || std::fabs(times[6] - times[2] - 5.0 / right_fps) > 0.002) {
      std::fprintf(stderr, "FAIL quantized-sync expected real-time playback, five %.3f fps steps and matching rights\n%s\n", fps, output.c_str());
      exit_code = EXIT_FAILURE;
    }
  } else if (scenario == Scenario::MultiRightSync) {
#ifdef TEST_WRAP_SEEK
    if (hud_speed != "@25") {
      std::fprintf(stderr, "FAIL expected 25 fps comparison clock in HUD, got %s\n", hud_speed.c_str());
      exit_code = EXIT_FAILURE;
    }
#endif

    // Five 25 fps steps advance six 30 fps frames or twelve 60 fps frames.
    // Swap puts the right video on the clipboard, then Tab selects the other one.
    const std::vector<double> times = copied_positions(output);

    if (times.size() != 5 || times[1] != 0.0 || !pts_near(times[2], 0.2) || !pts_near(times[3], 0.2) || !pts_near(times[4], 0.2)) {
      std::fprintf(stderr, "FAIL multi-right-sync expected seek to zero and all three inputs at 0.200 s\n");
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    } else if (!timing.check(times[0])) {
      exit_code = EXIT_FAILURE;
    } else if (output.find("Active right video: 2/2") == std::string::npos) {
      std::fprintf(stderr, "FAIL multi-right-sync Tab did not produce 'Active right video: 2/2'\n");
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS multi-right-sync presented left PTS %.3f and switched active right to 2/2\n", times[0]);
    }
  } else if (scenario == Scenario::TimeShiftSync) {
    // The right target is 2 * (left - 0.080). After one 25 fps step it
    // must have advanced two pictures, even when the second is a catch-up.
    const std::vector<double> times = copied_positions(output);

    if (times.size() != 4 || !pts_near(times[0], 1.2) || !pts_near(times[1], 1.24) || !pts_near(times[2], 2.32) || !pts_near(times[3], 1.24)) {
      std::fprintf(stderr, "FAIL time-shift-sync expected 1.200, 1.240, 2.320, 1.240 after seek, step, swap and failed seek\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS time-shift-sync kept the static offset and multiplier through catch-up and failed seek\n");
    }
  } else if (scenario == Scenario::SharedDecoderEof) {
    const std::vector<double> times = copied_positions(output);

    if (times.size() != 1 || !pts_near(times[0], 0.96)) {
      std::fprintf(stderr, "FAIL shared-decoder-eof expected the last frame at 0.960 s\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS shared-decoder-eof drained the last picture through the right fps filter\n");
    }
  } else if (scenario == Scenario::UnequalDurationLoop) {
    const std::vector<double> times = copied_positions(output);

    if (times.size() != 4 || unique_pts(times).size() < 3 || *std::max_element(times.begin(), times.end()) > 0.96) {
      print_pts_sequence("FAIL expected a loop confined to the shorter clip ", times);
      exit_code = EXIT_FAILURE;
    } else {
      std::puts("PASS unequal-duration-loop started at the end of the shorter input");
    }
  } else if (scenario == Scenario::FrameNavigation) {
    const std::vector<double> times = copied_positions(output);

    if (times.size() < 3) {
      std::fprintf(stderr, "FAIL frame-navigation expected 3 copied timestamps, got %zu\n", times.size());
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    } else {
      const double t0 = times[0];
      const double t1 = times[1];
      const double t2 = times[2];
      const double forward = t1 - t0;
      const double backward = t2 - t1;
      const double roundtrip = t2 - t0;

      std::printf("frame-navigation timestamps: T0=%.3f T1=%.3f T2=%.3f forward=%.3f backward=%.3f roundtrip=%.3f\n", t0, t1, t2, forward, backward, roundtrip);

      // 25 fps intra clips should move exactly one frame (~0.040 s).
      // Millisecond clipboard formatting can land on 0.039/0.041.
      if (!(t1 > t0)) {
        std::fprintf(stderr, "FAIL T1 (%.3f) is not greater than T0 (%.3f); forward=%.3f backward=%.3f\n", t1, t0, forward, backward);
        exit_code = EXIT_FAILURE;
      } else if (forward < 0.030 || forward > 0.050) {
        std::fprintf(stderr, "FAIL forward delta %.3f not in [0.030, 0.050]; T0=%.3f T1=%.3f T2=%.3f backward=%.3f\n", forward, t0, t1, t2, backward);
        exit_code = EXIT_FAILURE;
      } else if (!(t2 < t1)) {
        std::fprintf(stderr, "FAIL T2 (%.3f) is not less than T1 (%.3f); T0=%.3f forward=%.3f backward=%.3f\n", t2, t1, t0, forward, backward);
        exit_code = EXIT_FAILURE;
      } else if (backward < -0.050 || backward > -0.030) {
        std::fprintf(stderr, "FAIL backward delta %.3f not in [-0.050, -0.030]; T0=%.3f T1=%.3f T2=%.3f forward=%.3f\n", backward, t0, t1, t2, forward);
        exit_code = EXIT_FAILURE;
      } else if (std::fabs(roundtrip) > 0.015) {
        std::fprintf(stderr, "FAIL |T2-T0| %.3f exceeds 0.015; T0=%.3f T1=%.3f T2=%.3f forward=%.3f backward=%.3f\n", std::fabs(roundtrip), t0, t1, t2, forward, backward);
        exit_code = EXIT_FAILURE;
      } else {
        std::printf("PASS Shift+D / Shift+A presented one frame forward then one frame backward\n");
      }
    }
  } else if (scenario == Scenario::StartupForwardSeek) {
    const auto times = copied_positions(output);

    if (times.size() != 2 || !pts_near(times[0], 2.0) || !pts_near(times[1], 2.0)) {
      std::fprintf(stderr, "FAIL startup-forward-seek expected both inputs at 2.000 s\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS startup-forward-seek reached 2.000 s on both inputs\n");
    }
  } else if (scenario == Scenario::StartupKeyframe) {
    const auto times = copied_positions(output);

    if (times.size() != 3 || times[0] != 0.0 || times[1] <= 0.0 || times[2] != 0.0 || keyframe_landing_observations.size() != 1 ||
        keyframe_landing_observations.front().verification_status != playback_keyframe::KeyframeNavigationStatus::None) {
      std::fprintf(stderr, "FAIL startup-keyframe expected a step from zero and a return to the first keyframe\n");
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS startup-keyframe returned from %.3f to the first keyframe\n", times[1]);
    }
  } else if (scenario == Scenario::KeyframeNavigation) {
    const std::vector<double> times = copied_positions(output);

    if (times.size() < 7) {
      std::fprintf(stderr, "FAIL keyframe-navigation expected 7 copied timestamps, got %zu\n", times.size());
      exit_code = EXIT_FAILURE;
    } else if (output.find("Keyframe navigation unavailable") != std::string::npos) {
      std::fprintf(stderr, "FAIL keyframe-navigation reported unavailable on indexed fixtures\n");
      exit_code = EXIT_FAILURE;
    } else {
      const double t0 = times[0];
      const double after_next_kf = times[1];
      const double after_next_boundary = times[2];
      const double after_prev_kf = times[3];
      const double after_prev_boundary = times[4];
      const double to_keyframe = after_next_kf - t0;
      const double return_delta = after_prev_kf - after_next_kf;

      std::printf("keyframe-navigation timestamps: T0=%.3f next_kf=%.3f prev_kf=%.3f jump=%.3f return=%.3f\n", t0, after_next_kf, after_prev_kf, to_keyframe, return_delta);

      if (to_keyframe < 1.90 || to_keyframe > 2.10) {
        std::fprintf(stderr, "FAIL next-keyframe jump %.3f not in [1.90, 2.10] (50-frame GOP at 25 fps)\n", to_keyframe);
        exit_code = EXIT_FAILURE;
      } else if (return_delta > -1.90 || return_delta < -2.10) {
        std::fprintf(stderr, "FAIL prev-keyframe delta %.3f not in [-2.10, -1.90]\n", return_delta);
        exit_code = EXIT_FAILURE;
      } else if (std::fabs(after_next_boundary - after_next_kf) > 0.05) {
        std::fprintf(stderr, "FAIL next-keyframe boundary changed position %.3f -> %.3f\n", after_next_kf, after_next_boundary);
        exit_code = EXIT_FAILURE;
      } else if (std::fabs(after_prev_kf) > 0.05) {
        std::fprintf(stderr, "FAIL prev-keyframe did not land on first keyframe (got %.3f)\n", after_prev_kf);
        exit_code = EXIT_FAILURE;
      } else if (std::fabs(after_prev_boundary - after_prev_kf) > 0.05) {
        std::fprintf(stderr, "FAIL prev-keyframe boundary changed position %.3f -> %.3f\n", after_prev_kf, after_prev_boundary);
        exit_code = EXIT_FAILURE;
      } else if (times[5] < after_next_kf + 0.50 || times[5] > after_next_kf + 1.70) {
        std::fprintf(stderr, "FAIL final-GOP setup did not advance into final GOP: %.3f -> %.3f\n", after_next_kf, times[5]);
        exit_code = EXIT_FAILURE;
      } else if (std::fabs(times[6] - times[5]) > 0.05) {
        std::fprintf(stderr, "FAIL next-keyframe from final GOP rewound: %.3f -> %.3f\n", times[5], times[6]);
        exit_code = EXIT_FAILURE;
      } else {
        std::printf("PASS Ctrl+Shift+D/A seeked coherent keyframes on left or active right input\n");
      }
    }
  } else if (scenario == Scenario::KeyframeNavigationEof || scenario == Scenario::KeyframeNavigationEofRecovery) {
    const std::vector<double> times = copied_positions(output);
    const bool expect_forward_landing = scenario == Scenario::KeyframeNavigationEofRecovery;

    print_pts_stdout("keyframe-navigation-eof timestamps: ", times);

    if (times.size() != 3 || times[0] < 2.40 || times[0] > 2.50) {
      std::fprintf(stderr, "FAIL keyframe-navigation-eof did not start at the shorter clip's tail\n");
      exit_code = EXIT_FAILURE;
    } else if (!expect_forward_landing && std::fabs(times[1] - times[0]) > 0.001) {
      std::fprintf(stderr, "FAIL next keyframe moved the paused playhead past the shared range\n");
      exit_code = EXIT_FAILURE;
    } else if (keyframe_landing_observations.size() != (expect_forward_landing ? 2 : 1) || std::fabs(times[2] - 2.0) > 0.1) {
      std::fprintf(stderr, "FAIL previous keyframe did not return to the shared range (%zu landings)\n", keyframe_landing_observations.size());
      exit_code = EXIT_FAILURE;
    } else {
      std::printf("PASS paused keyframe navigation at the shorter clip's end\n");
    }
  } else if (scenario == Scenario::KeyframeNavigationGop25) {
    const std::vector<double> times = copied_positions(output);

    if (times.size() < 4) {
      std::fprintf(stderr, "FAIL keyframe-navigation-gop25 expected 4 left copied timestamps, got %zu\n", times.size());
      exit_code = EXIT_FAILURE;
    } else if (output.find("Keyframe navigation unavailable") != std::string::npos) {
      std::fprintf(stderr, "FAIL keyframe-navigation-gop25 reported unavailable on indexed fixtures\n");
      exit_code = EXIT_FAILURE;
    } else {
      const double t0 = times[0];
      const double d1 = times[1] - t0;
      const double d2 = times[2] - times[1];
      const double d_back = times[3] - times[2];

      std::printf("keyframe-navigation-gop25 symmetric fixtures: T0=%.3f T1=%.3f T2=%.3f T3=%.3f d1=%.3f d2=%.3f back=%.3f\n", t0, times[1], times[2], times[3], d1, d2, d_back);

      std::vector<double> expect_forward_steps;
      std::vector<double> expect_backward_steps;

      if (playback_keyframe::libavformat_index_api_available() && !resolved.empty()) {
        AVFormatContext* format_context = nullptr;

        if (avformat_open_input(&format_context, resolved[0].c_str(), nullptr, nullptr) >= 0 && avformat_find_stream_info(format_context, nullptr) >= 0) {
          const int video_stream = av_find_best_stream(format_context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
          const AVStream* stream = format_context->streams[video_stream];

          const float start_time = stream->start_time != AV_NOPTS_VALUE ? static_cast<float>(av_q2d(stream->time_base) * stream->start_time) : 0.0F;
          const char* expected_start_ms = std::getenv("KEYFRAME_NAV_EXPECT_START_MS");

          if (expected_start_ms != nullptr && std::fabs(start_time * 1000.0 - std::atof(expected_start_ms)) > 0.1) {
            std::fprintf(stderr, "FAIL keyframe navigation test input has unexpected start time %.6f\n", start_time);
            exit_code = EXIT_FAILURE;
          }

          const playback_keyframe::KeyframeIndexSnapshot snapshot = playback_keyframe::capture_verified_keyframe_index_snapshot(format_context, video_stream);
          std::vector<double> key_positions;

          for (const playback_keyframe::IndexEntry& entry : snapshot.entries) {
            if ((entry.flags & AVINDEX_KEYFRAME) == 0) {
              continue;
            }

            const int64_t pts = playback_keyframe::index_entry_presentation_timestamp(snapshot, entry);
            if (pts == AV_NOPTS_VALUE) {
              continue;
            }

            key_positions.push_back(playback_keyframe::stream_timestamp_to_demuxer_seconds(pts, snapshot.time_base));
          }

          if (key_positions.size() >= 2) {
            // Clipboard PTS is normalized to zero; keyframe index PTS is absolute.
            const auto adjacent_forward_from = [&](const double display_position) {
              const double demuxer_position = display_position + start_time;
              const playback_keyframe::AdjacentKeyframe next = playback_keyframe::find_adjacent_keyframe(snapshot, +1, static_cast<float>(demuxer_position));

              if (next.status == playback_keyframe::AdjacentKeyframeStatus::Ok) {
                return static_cast<double>(next.demuxer_position_seconds) - demuxer_position;
              }

              return 0.0;
            };

            expect_forward_steps.push_back(adjacent_forward_from(t0));
            expect_forward_steps.push_back(adjacent_forward_from(times[1]));

            const double back_reference = times[2] + start_time;
            const playback_keyframe::AdjacentKeyframe back = playback_keyframe::find_adjacent_keyframe(snapshot, -1, static_cast<float>(back_reference));

            if (back.status == playback_keyframe::AdjacentKeyframeStatus::Ok) {
              expect_backward_steps.push_back(static_cast<double>(back.demuxer_position_seconds) - back_reference);
            }
          }

          avformat_close_input(&format_context);
        }
      }

      constexpr double kTol = 0.08;

      const auto step_near = [&](const double got, const double expect) { return std::fabs(got - expect) <= kTol; };

      const double exp_d1 = expect_forward_steps.size() > 0 ? expect_forward_steps[0] : 1.0;
      const double exp_d2 = expect_forward_steps.size() > 1 ? expect_forward_steps[1] : exp_d1;

      const double exp_back = expect_backward_steps.size() > 0 ? expect_backward_steps[0] : -exp_d2;

      if (d1 <= 0.10 || d2 <= 0.10) {
        std::fprintf(stderr, "FAIL GOP25 forward keyframe navigation did not advance: %.3f, %.3f\n", d1, d2);
        exit_code = EXIT_FAILURE;
      } else if (!step_near(d1, exp_d1)) {
        std::fprintf(stderr, "FAIL GOP25 forward step 1 delta %.3f not ~%.3f\n", d1, exp_d1);
        exit_code = EXIT_FAILURE;
      } else if (!step_near(d2, exp_d2)) {
        std::fprintf(stderr, "FAIL GOP25 forward step 2 delta %.3f not ~%.3f\n", d2, exp_d2);
        exit_code = EXIT_FAILURE;
      } else if (!step_near(d_back, exp_back)) {
        std::fprintf(stderr, "FAIL GOP25 backward step delta %.3f not ~%.3f\n", d_back, exp_back);
        exit_code = EXIT_FAILURE;
      } else {
        std::printf("PASS Ctrl+Shift+D/A keyframe steps on symmetric GOP-25 fixtures (left PTS)\n");
      }
    }
  } else if (scenario == Scenario::KeyframeNavigationAsymmetric) {
    const std::vector<double> times = copied_positions(output);

    if (times.size() < 4) {
      std::fprintf(stderr, "FAIL keyframe-navigation-asymmetric expected 4 left copied timestamps, got %zu\n", times.size());
      exit_code = EXIT_FAILURE;
    } else if (output.find("Keyframe navigation unavailable") != std::string::npos) {
      std::fprintf(stderr, "FAIL keyframe-navigation-asymmetric reported unavailable on indexed fixtures\n");
      exit_code = EXIT_FAILURE;
    } else {
      const double t0 = times[0];
      const double d1 = times[1] - t0;
      const double d2 = times[2] - times[1];
      const double d_back = times[3] - times[2];

      std::printf("keyframe-navigation-asymmetric: T0=%.3f T1=%.3f T2=%.3f T3=%.3f d1=%.3f d2=%.3f back=%.3f\n", t0, times[1], times[2], times[3], d1, d2, d_back);

      std::vector<double> union_steps_forward;
      std::vector<double> union_steps_backward;

      if (playback_keyframe::libavformat_index_api_available() && resolved.size() >= 2) {
        auto key_positions_for = [](const std::string& path) {
          std::vector<double> positions;
          AVFormatContext* format_context = nullptr;

          if (avformat_open_input(&format_context, path.c_str(), nullptr, nullptr) < 0) {
            return positions;
          }

          if (avformat_find_stream_info(format_context, nullptr) < 0) {
            avformat_close_input(&format_context);

            return positions;
          }

          const int video_stream = av_find_best_stream(format_context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);

          const playback_keyframe::KeyframeIndexSnapshot snapshot = playback_keyframe::capture_verified_keyframe_index_snapshot(format_context, video_stream);

          for (const playback_keyframe::IndexEntry& entry : snapshot.entries) {
            if ((entry.flags & AVINDEX_KEYFRAME) == 0) {
              continue;
            }

            const int64_t pts = playback_keyframe::index_entry_presentation_timestamp(snapshot, entry);
            if (pts == AV_NOPTS_VALUE) {
              continue;
            }

            positions.push_back(playback_keyframe::stream_timestamp_to_demuxer_seconds(pts, snapshot.time_base));
          }

          avformat_close_input(&format_context);

          std::sort(positions.begin(), positions.end());
          positions.erase(std::unique(positions.begin(), positions.end(), [](const double a, const double b) { return std::fabs(a - b) <= 0.04; }), positions.end());

          return positions;
        };

        const std::vector<double> left_keys = key_positions_for(resolved[0]);
        const std::vector<double> right_keys = key_positions_for(resolved[1]);

        std::vector<double> union_keys = left_keys;

        for (const double key : right_keys) {
          const bool duplicate = std::any_of(union_keys.begin(), union_keys.end(), [&](const double existing) { return std::fabs(existing - key) <= 0.04; });

          if (!duplicate) {
            union_keys.push_back(key);
          }
        }

        std::sort(union_keys.begin(), union_keys.end());

        const auto forward_delta_from = [&](const double reference) {
          for (const double key : union_keys) {
            if (key > reference + 0.04) {
              return key - reference;
            }
          }

          return -1.0;
        };

        const auto backward_delta_from = [&](const double reference) {
          for (auto it = union_keys.rbegin(); it != union_keys.rend(); ++it) {
            if (*it < reference - 0.04) {
              return *it - reference;
            }
          }

          return 1.0;
        };

        union_steps_forward.push_back(forward_delta_from(t0));
        union_steps_forward.push_back(forward_delta_from(times[1]));
        union_steps_backward.push_back(backward_delta_from(times[2]));
      }

      const auto step_near = [](const double value, const double expected) { return std::fabs(value - expected) <= 0.12; };

      const double exp_d1 = union_steps_forward.size() > 0 ? union_steps_forward[0] : 1.0;
      const double exp_d2 = union_steps_forward.size() > 1 ? union_steps_forward[1] : 1.0;
      const double exp_back = union_steps_backward.empty() ? -1.0 : union_steps_backward[0];

      bool steps_ok = true;

      const auto expect_forward = [&](const double delta, const double expected, const char* label) {
        if (expected < 0.0) {
          if (std::fabs(delta) > 0.05) {
            std::fprintf(stderr, "FAIL %s delta %.3f expected boundary hold\n", label, delta);
            steps_ok = false;
          }

          return;
        }

        if (!step_near(delta, expected)) {
          std::fprintf(stderr, "FAIL %s delta %.3f not ~%.3f\n", label, delta, expected);
          steps_ok = false;
        }
      };

      expect_forward(d1, exp_d1, "asymmetric union forward step 1");
      expect_forward(d2, exp_d2, "asymmetric union forward step 2");

      if (!step_near(d_back, exp_back)) {
        std::fprintf(stderr, "FAIL asymmetric union backward step delta %.3f not ~%.3f\n", d_back, exp_back);
        steps_ok = false;
      }

      if (steps_ok) {
        std::printf("PASS Ctrl+Shift+D/A union keyframes on asymmetric GOP fixtures (order-independent)\n");
      } else {
        exit_code = EXIT_FAILURE;
      }
    }
  } else if (scenario == Scenario::KeyframeNavigationUnionTimeShift) {
    const auto near = [&](const double a, const double b) { return std::fabs(a - b) <= kUnionTol; };

    const char* steps_env = std::getenv("KEYFRAME_NAV_STEPS");
    const int step_count = (steps_env != nullptr && steps_env[0] != '\0') ? std::max(1, std::atoi(steps_env)) : 3;
    const std::vector<double> clipboard = copied_positions(output);

    std::vector<double> times;

    if (!clipboard.empty()) {
      // Only the paused baseline is read from the displayed left PTS.
      times.push_back(clipboard[0]);
    }

    if (clipboard.empty()) {
      std::fprintf(stderr, "FAIL union-time-shift missing baseline clipboard timestamp\n");
      exit_code = EXIT_FAILURE;
    } else if (keyframe_landing_observations.size() != static_cast<size_t>(step_count)) {
      std::fprintf(stderr, "FAIL union-time-shift expected %d landing observations, got %zu\n", step_count, keyframe_landing_observations.size());
      exit_code = EXIT_FAILURE;
    } else if (!append_verified_union_landings(times, keyframe_landing_observations)) {
      exit_code = EXIT_FAILURE;
    } else if (output.find("Keyframe navigation unavailable") != std::string::npos || output.find("LandingFailed") != std::string::npos || output.find("Landing failed") != std::string::npos) {
      std::fprintf(stderr, "FAIL union-time-shift reported keyframe navigation failure\n");
      exit_code = EXIT_FAILURE;
    } else {
      print_pts_stdout("union-time-shift observed: ", times);

      const char* expect_env = std::getenv("KEYFRAME_NAV_EXPECT");
      std::vector<double> expected;

      if (expect_env != nullptr && expect_env[0] != '\0') {
        const char* cursor = expect_env;

        while (*cursor != '\0') {
          char* end = nullptr;
          const double value = std::strtod(cursor, &end);

          if (end == cursor) {
            break;
          }

          expected.push_back(value);
          cursor = end;

          while (*cursor == ',' || *cursor == ' ') {
            ++cursor;
          }
        }
      }

      bool ok = true;

      if (!expected.empty()) {
        if (times.size() < expected.size()) {
          std::fprintf(stderr, "FAIL union-time-shift expected %zu timestamps, got %zu\n", expected.size(), times.size());
          ok = false;
        } else {
          for (size_t i = 0; i < expected.size(); ++i) {
            if (!near(times[i], expected[i])) {
              std::fprintf(stderr, "FAIL union-time-shift index %zu expected ~%.3f got %.3f (shift_ms=%" PRId64 ")\n", i, expected[i], times[i], config.time_shift.offset_ms);
              ok = false;
              break;
            }

            if (i > 0 && !(times[i] > times[i - 1] + 0.005)) {
              std::fprintf(stderr, "FAIL union-time-shift stall at %zu: %.3f -> %.3f (shift_ms=%" PRId64 ")\n", i, times[i - 1], times[i], config.time_shift.offset_ms);
              ok = false;
              break;
            }
          }
        }
      } else {
        const double shift_s = static_cast<double>(config.time_shift.offset_ms) / 1000.0;
        const bool backward = std::getenv("KEYFRAME_NAV_BACKWARD") != nullptr && std::getenv("KEYFRAME_NAV_BACKWARD")[0] == '1';
        const char* steps_env = std::getenv("KEYFRAME_NAV_STEPS");

        const int step_count = (steps_env != nullptr && steps_env[0] != '\0') ? std::max(1, std::atoi(steps_env)) : 3;
        const size_t expected_samples = static_cast<size_t>(step_count + 1);

        bool dense_left_fixture = false;
        bool sparse_left_reversed = false;

        if (resolved.size() >= 2) {
          dense_left_fixture = path_contains_basename(resolved[0], "kf_union_left_48") && path_contains_basename(resolved[1], "kf_union_right_sparse_48");
          sparse_left_reversed = path_contains_basename(resolved[0], "kf_union_right_sparse_48") && path_contains_basename(resolved[1], "kf_union_left_48");
        }

        if (backward) {
          for (size_t i = 1; i < times.size(); ++i) {
            const double delta = times[i] - times[i - 1];

            if (!(delta < -kUnionMinForwardStepS)) {
              std::fprintf(stderr, "FAIL union-time-shift backward stall at %zu: %.3f -> %.3f\n", i, times[i - 1], times[i]);
              ok = false;
              break;
            }
          }
        } else if ((dense_left_fixture || sparse_left_reversed) && std::fabs(shift_s - 0.04) <= 0.001) {
          const std::vector<double> lattice = dense_left_fixture ? synthetic_union_lattice_dense_left_sparse_right(shift_s) : synthetic_union_lattice_sparse_left_dense_right(shift_s);

          if (times.size() != expected_samples) {
            std::fprintf(stderr, "FAIL union-time-shift expected %zu timestamps (steps=%d), got %zu\n", expected_samples, step_count, times.size());
            ok = false;
          }

          if (ok && times[0] < 0.0) {
            std::fprintf(stderr, "FAIL union-time-shift initial timestamp %.3f invalid\n", times[0]);
            ok = false;
          }

          for (size_t i = 1; ok && i < times.size(); ++i) {
            const double delta = times[i] - times[i - 1];

            if (!(times[i] > times[i - 1] + kUnionMinForwardStepS)) {
              std::fprintf(stderr, "FAIL union-time-shift stall at %zu: %.3f -> %.3f (shift_ms=%" PRId64 ")\n", i, times[i - 1], times[i], config.time_shift.offset_ms);
              ok = false;
              break;
            }

            if (delta > kUnionMaxForwardStepS) {
              std::fprintf(stderr, "FAIL union-time-shift step %zu delta %.3f exceeds dense-GOP bound %.3f\n", i, delta, kUnionMaxForwardStepS);
              ok = false;
              break;
            }

            double successor = 0.0;

            if (!union_lattice_forward_successor(lattice, times[i - 1], &successor)) {
              std::fprintf(stderr, "FAIL union-time-shift no forward union key after %.3f at step %zu\n", times[i - 1], i);
              ok = false;
              break;
            }

            if (!near_union_lattice(times[i], successor)) {
              std::fprintf(stderr, "FAIL union-time-shift index %zu expected next union key ~%.3f got %.3f (prev=%.3f shift_ms=%" PRId64 ")\n", i, successor, times[i], times[i - 1], config.time_shift.offset_ms);
              ok = false;
              break;
            }
          }
        } else if (shift_s > 0.0 && !backward) {
          if (times.size() != expected_samples) {
            std::fprintf(stderr, "FAIL union-time-shift expected %zu timestamps (steps=%d), got %zu\n", expected_samples, step_count, times.size());
            ok = false;
          }

          for (size_t i = 1; ok && i < times.size(); ++i) {
            const double delta = times[i] - times[i - 1];

            if (!(delta > kUnionMinForwardStepS)) {
              std::fprintf(stderr, "FAIL union-time-shift forward stall at %zu: %.3f -> %.3f\n", i, times[i - 1], times[i]);
              ok = false;
              break;
            }

            if (delta > kUnionMaxForwardStepS) {
              std::fprintf(stderr, "FAIL union-time-shift step %zu delta %.3f exceeds plausible GOP step\n", i, delta);
              ok = false;
              break;
            }
          }
        }
      }

      if (ok) {
        std::printf("PASS union keyframe navigation with right time shift offset_ms=%" PRId64 "\n", config.time_shift.offset_ms);
      } else {
        exit_code = EXIT_FAILURE;
      }
    }
  } else if (scenario == Scenario::BufferForwardOnly || scenario == Scenario::BufferPingPong) {
    const std::vector<double> times = copied_positions(output);
    const char* name = (scenario == Scenario::BufferForwardOnly) ? "ForwardOnly" : "PingPong";

    print_pts_stdout((std::string(name) + " observed: ").c_str(), times);

    if (times.size() < 8) {
      std::fprintf(stderr, "FAIL %s expected at least 8 copied timestamps, got %zu\n", name, times.size());
      print_pts_sequence((std::string(name) + " observed: ").c_str(), times);

      exit_code = EXIT_FAILURE;
    } else {
      const double newest = times[0];
      const double middle = newest - 0.040;
      const double oldest = newest - 0.080;
      const std::vector<double> unique = unique_pts(std::vector<double>(times.begin() + 1, times.end()));

      print_pts_stdout((std::string(name) + " unique after start: ").c_str(), unique);

      bool lattice_ok = true;

      for (const double t : times) {
        if (!pts_near(t, newest) && !pts_near(t, middle) && !pts_near(t, oldest)) {
          lattice_ok = false;
        }
      }

      size_t start = 0;

      if (!unique.empty() && pts_near(unique[0], newest)) {
        start = 1;
      }

      if (!lattice_ok) {
        std::fprintf(stderr, "FAIL %s PTS left the 3-frame history lattice; newest=%.3f\n", name, newest);
        print_pts_sequence((std::string(name) + " observed: ").c_str(), times);

        exit_code = EXIT_FAILURE;
      } else if (unique.size() <= start + 2) {
        std::fprintf(stderr, "FAIL %s did not traverse history; newest=%.3f unique=%zu\n", name, newest, unique.size());
        print_pts_sequence((std::string(name) + " observed: ").c_str(), times);

        exit_code = EXIT_FAILURE;
      } else if (scenario == Scenario::BufferForwardOnly) {
        // Offset 0 wraps to last (oldest), then decrements toward newest.
        const double cycle[3] = {oldest, middle, newest};
        bool followed = true;

        for (size_t i = start, step = 0; i < unique.size(); ++i, ++step) {
          if (!pts_near(unique[i], cycle[step % 3])) {
            followed = false;
            break;
          }
        }

        if (!followed) {
          std::fprintf(stderr, "FAIL ForwardOnly unique sequence did not wrap oldest→middle→newest; newest=%.3f\n", newest);
          print_pts_sequence("ForwardOnly observed: ", times);

          exit_code = EXIT_FAILURE;
        } else {
          std::printf("PASS ForwardOnly wrapped from newest to oldest and replayed history\n");
        }
      } else {
        // From offset 0 / forward: flip, step to middle, continue to oldest,
        // bounce back through middle to newest. No stay-in-place endpoint.
        const double cycle[4] = {middle, oldest, middle, newest};
        bool followed = true;
        bool bounced = false;

        for (size_t i = start, step = 0; i < unique.size(); ++i, ++step) {
          if (!pts_near(unique[i], cycle[step % 4])) {
            followed = false;
            break;
          }

          if (step >= 2) {
            bounced = true;
          }
        }

        if (!followed || !bounced) {
          std::fprintf(stderr, "FAIL PingPong unique sequence did not bounce middle→oldest→middle→newest; newest=%.3f\n", newest);
          print_pts_sequence("PingPong observed: ", times);

          exit_code = EXIT_FAILURE;
        } else {
          std::printf("PASS PingPong reached the oldest frame and reversed through history\n");
        }
      }
    }
  } else if (is_stress_scenario(scenario)) {
    const std::vector<double> times = copied_positions(output);
    const double expected_storm = (scenario == Scenario::SeekBurstForward) ? 10.0 : 9.0;

    if (watchdog_fired.load()) {
      print_stress_failure(scenario, "in-process watchdog fired before helper finished", times, expected_storm);
      exit_code = EXIT_FAILURE;
    } else if (times.size() < 3) {
      print_stress_failure(scenario, "expected T0 T1 T2 copied timestamps", times, expected_storm);
      exit_code = EXIT_FAILURE;
    } else {
      const double t0 = times[0];
      const double t1 = times[1];
      const double t2 = times[2];
      const double storm = t1 - t0;
      const double step = t2 - t1;

      std::printf("%s timestamps: T0=%.3f T1=%.3f T2=%.3f storm=%.3f step=%.3f events=%d\n", scenario_name(scenario), t0, t1, t2, storm, step, events_pushed.load());

      if (t0 < 0.0 || t0 > 8.0) {
        print_stress_failure(scenario, "T0 is not a plausible paused start PTS", times, expected_storm);
        exit_code = EXIT_FAILURE;
      } else if (t1 < 0.0 || t1 > 19.50) {
        print_stress_failure(scenario, "T1 is outside the 20s fixture", times, expected_storm);
        exit_code = EXIT_FAILURE;
      } else if (!pts_near(storm, expected_storm)) {
        print_stress_failure(scenario, "storm delta does not match the sum of all seek commands", times, expected_storm);
        exit_code = EXIT_FAILURE;
      } else if (!(t2 > t1)) {
        print_stress_failure(scenario, "post-storm Shift+D did not advance PTS", times, expected_storm);
        exit_code = EXIT_FAILURE;
      } else if (step < 0.030 || step > 0.050) {
        print_stress_failure(scenario, "post-storm Shift+D was not one 25 fps frame", times, expected_storm);
        exit_code = EXIT_FAILURE;
      } else {
        std::printf("PASS %s accounted for all seek commands and Shift+D advanced one frame\n", scenario_name(scenario));
      }
    }
  } else if (scenario == Scenario::CropCopy) {
    auto fail_crop = [&](const char* message) {
      std::fprintf(stderr, "FAIL crop-copy: %s\n", message);
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    };

    std::vector<FilterDump> dumps;
    constexpr size_t kExpectedDumps = 33;

    if (g_crop_copy_checkpoint.failed.load()) {
      std::string checkpoint_message;

      {
        std::lock_guard<std::mutex> lock(g_crop_copy_checkpoint.message_mutex);
        checkpoint_message = g_crop_copy_checkpoint.message;
      }

      fail_crop(checkpoint_message.empty() ? "undo+Ctrl+R checkpoint failed" : checkpoint_message.c_str());
    } else {
      const std::vector<FilterDump> all_dumps = parse_display_filters(output);

      if (official_display_dump_indices.size() != kExpectedDumps) {
        fail_crop("expected 33 official Shift+X dump markers");
      } else {
        dumps.reserve(kExpectedDumps);

        for (size_t i = 0; i < official_display_dump_indices.size(); ++i) {
          const size_t index = official_display_dump_indices[i];

          if (index == kInvalidDisplayDumpIndex) {
            std::fprintf(stderr, "FAIL crop-copy: official dump %zu did not receive a new Display state line after Shift+X\n", i);
            fail_crop("official Shift+X dump missing delayed response");
            break;
          }

          if (index >= all_dumps.size()) {
            std::fprintf(stderr, "FAIL crop-copy: official dump %zu index %zu out of range (%zu Display state lines)\n", i, index, all_dumps.size());
            fail_crop("official Shift+X dump index out of range");
            break;
          }

          if (i > 0 && official_display_dump_indices[i - 1] != kInvalidDisplayDumpIndex && index <= official_display_dump_indices[i - 1]) {
            std::fprintf(stderr, "FAIL crop-copy: official dump %zu index %zu is not after dump %zu index %zu\n", i, index, i - 1, official_display_dump_indices[i - 1]);
            fail_crop("official Shift+X dump indices are not strictly increasing");
            break;
          }

          dumps.push_back(all_dumps[index]);
        }
      }
    }

    if (!dumps.empty()) {
      print_filter_dumps(dumps);
    }

    // dump  0 left crop A (R0 selected, uncropped)
    // dump  1 after Swap only (same selection, logical filters unchanged)
    // dump  2 R1 crop B
    // dump  3 R0 crop C
    // dump  4 after Ctrl+Shift+L, R0
    // dump  5 after Ctrl+Shift+L, R1
    // dump  6 after Ctrl+Shift+L, R2
    // dump  7 after undo, R0
    // dump  8 after undo, R1
    // dump  9 after undo, R2
    // dump 10 swapped Ctrl+Shift+L, R1 (source); only visual right / logical left updated
    // dump 11 swapped Ctrl+Shift+L, R0 unchanged
    // dump 12 swapped Ctrl+Shift+L, R2 unchanged
    // dump 13 swapped undo, R0
    // dump 14 swapped undo, R1
    // dump 15 swapped undo, R2
    // dump 16 Ctrl+Shift+R normal, R1 (source)
    // dump 17 Ctrl+Shift+R normal, R0 (untouched)
    // dump 18 Ctrl+Shift+R undo, R1
    // dump 19 Ctrl+Shift+R swapped, R0 (dest)
    // dump 20 Ctrl+Shift+R swapped undo, R0
    // dump 21 R1 recrop D
    // dump 22 R2 after R1 recrop
    // dump 23 after undo while R2 selected
    // dump 24 R1 after that undo
    // dump 25 Ctrl+L, R1 (left cleared)
    // dump 26 Ctrl+R, R1 (R1 cleared)
    // dump 27 Ctrl+R, R0 unchanged
    // dump 28 undo Ctrl+R, R1 restored
    // dump 29 swapped Ctrl+L, R1 cleared; left unchanged
    // dump 30 swapped Ctrl+L, R0 unchanged
    // dump 31 swapped Ctrl+R, left cleared; R1 unchanged
    // dump 32 undo swapped Ctrl+R, left restored
    if (dumps.size() < kExpectedDumps) {
      fail_crop("expected 33 Shift+X filter dumps");
    } else if (output.find("Copied left crop to all right videos") == std::string::npos) {
      fail_crop("normal/swapped Ctrl+Shift+L did not notify");
    } else if (output.find("Copied right crop to left") == std::string::npos) {
      fail_crop("Ctrl+Shift+R did not notify");
    } else if (output.find("Cleared left crop") == std::string::npos || output.find("Cleared right crop") == std::string::npos) {
      fail_crop("Ctrl+L/R did not notify");
    } else if (output.find("Active right video: 2/3") == std::string::npos || output.find("Active right video: 3/3") == std::string::npos) {
      fail_crop("did not select Right 1 and Right 2");
    } else {
      const std::string crop_a = crop_token(dumps[0].left);
      const std::string crop_b = crop_token(dumps[2].right);
      const std::string crop_c = crop_token(dumps[3].right);
      const std::string crop_d = crop_token(dumps[21].right);

      const std::string crop_a_640 = mapped_crop_token(crop_a, 320, 180, 640, 360);
      const std::string crop_a_160 = mapped_crop_token(crop_a, 320, 180, 160, 90);
      const std::string crop_b_320 = mapped_crop_token(crop_b, 320, 180, 320, 180);
      const std::string crop_b_640 = mapped_crop_token(crop_b, 320, 180, 640, 360);
      const std::string crop_b_160 = mapped_crop_token(crop_b, 320, 180, 160, 90);

      if (crop_a.empty() || crop_b.empty() || crop_c.empty() || crop_d.empty()) {
        fail_crop("interactive crops did not appear in the effective filter chain");
      } else if (crop_a == crop_b || crop_a == crop_c || crop_b == crop_c || crop_d == crop_b) {
        fail_crop("interactive crops were not distinct");
      } else if (dumps[0].swapped != "false" || dumps[0].right_id != "1") {
        fail_crop("initial Shift+X did not report swapped=false right=1");
      } else if (dumps[1].swapped != "true" || dumps[1].right_id != "1") {
        fail_crop("Swap did not report swapped=true with the same right=1");
      } else if (dumps[0].visual_left.empty() || dumps[0].visual_right.empty() || dumps[0].visual_left == dumps[0].visual_right) {
        fail_crop("pre-Swap visual sizes were missing or identical");
      } else if (dumps[1].visual_left != dumps[0].visual_right || dumps[1].visual_right != dumps[0].visual_left) {
        fail_crop("Swap did not exchange visual_left/visual_right");
      } else if (dumps[1].left != dumps[0].left || dumps[1].right != dumps[0].right) {
        fail_crop("Swap exchanged or changed logical filters_left/right");
      } else if (dumps[2].swapped != "false" || dumps[2].right_id != "2") {
        fail_crop("selecting Right 1 did not report right=2");
      } else if (crop_token(dumps[0].right) != "" || crop_token(dumps[2].left) != crop_a) {
        fail_crop("left crop leaked onto R0, or left changed while cropping R1");
      } else if (crop_token(dumps[4].left) != crop_a || crop_token(dumps[4].right) != crop_a_640) {
        fail_crop("normal Ctrl+Shift+L did not map left crop onto 640x360 R0, or changed left");
      } else if (crop_token(dumps[5].left) != crop_a || crop_token(dumps[5].right) != crop_a) {
        fail_crop("normal Ctrl+Shift+L did not copy left crop onto same-size R1");
      } else if (crop_token(dumps[6].left) != crop_a || crop_token(dumps[6].right) != crop_a_160) {
        fail_crop("normal Ctrl+Shift+L did not map left crop onto 160x90 R2");
      } else if (crop_token(dumps[7].left) != crop_a || crop_token(dumps[7].right) != crop_c) {
        fail_crop("undo Ctrl+Shift+L did not restore R0's previous crop, or changed left");
      } else if (crop_token(dumps[8].left) != crop_a || crop_token(dumps[8].right) != crop_b) {
        fail_crop("undo Ctrl+Shift+L did not restore R1's previous crop");
      } else if (crop_token(dumps[9].left) != crop_a || crop_token(dumps[9].right) != "") {
        fail_crop("undo Ctrl+Shift+L did not restore R2 to uncropped");
      } else if (crop_token(dumps[10].left) != crop_b_320 || crop_token(dumps[10].right) != crop_b) {
        fail_crop("swapped Ctrl+Shift+L did not copy R1 crop onto visual right (logical left), or changed the R1 source");
      } else if (crop_token(dumps[11].left) != crop_b_320 || crop_token(dumps[11].right) != crop_c) {
        fail_crop("swapped Ctrl+Shift+L changed R0, or lost the visual-right copy");
      } else if (crop_token(dumps[12].left) != crop_b_320 || crop_token(dumps[12].right) != "") {
        fail_crop("swapped Ctrl+Shift+L changed R2, or lost the visual-right copy");
      } else if (crop_token(dumps[13].left) != crop_a || crop_token(dumps[13].right) != crop_c) {
        fail_crop("undo swapped Ctrl+Shift+L did not restore left, or changed R0");
      } else if (crop_token(dumps[14].left) != crop_a || crop_token(dumps[14].right) != crop_b) {
        fail_crop("undo swapped Ctrl+Shift+L changed the R1 source");
      } else if (crop_token(dumps[15].left) != crop_a || crop_token(dumps[15].right) != "") {
        fail_crop("undo swapped Ctrl+Shift+L changed R2");
      } else if (crop_token(dumps[16].left) != crop_b_320 || crop_token(dumps[16].right) != crop_b) {
        fail_crop("Ctrl+Shift+R normal did not copy R1 crop onto logical left");
      } else if (crop_token(dumps[17].left) != crop_b_320 || crop_token(dumps[17].right) != crop_c) {
        fail_crop("Ctrl+Shift+R normal changed R0, or left was not the only destination");
      } else if (crop_token(dumps[18].left) != crop_a || crop_token(dumps[18].right) != crop_b) {
        fail_crop("undo Ctrl+Shift+R normal did not restore only logical left");
      } else if (crop_token(dumps[19].left) != crop_a || crop_token(dumps[19].right) != crop_a_640) {
        fail_crop("Ctrl+Shift+R swapped did not map logical left onto 640x360 R0");
      } else if (crop_token(dumps[20].left) != crop_a || crop_token(dumps[20].right) != crop_c) {
        fail_crop("undo Ctrl+Shift+R swapped did not restore only R0");
      } else if (crop_token(dumps[21].left) != crop_a || crop_token(dumps[21].right) != crop_d) {
        fail_crop("R1 recrop did not change only R1");
      } else if (crop_token(dumps[22].left) != crop_a || crop_token(dumps[22].right) != "") {
        fail_crop("R1 recrop changed R2");
      } else if (crop_token(dumps[23].left) != crop_a || crop_token(dumps[23].right) != "") {
        fail_crop("undo after selecting R2 changed R2");
      } else if (crop_token(dumps[24].left) != crop_a || crop_token(dumps[24].right) != crop_b) {
        fail_crop("undo after selecting R2 did not restore R1");
      } else if (crop_token(dumps[25].left) != "" || crop_token(dumps[25].right) != crop_b) {
        fail_crop("Ctrl+L did not clear only logical left");
      } else if (crop_token(dumps[26].left) != crop_a || crop_token(dumps[26].right) != "") {
        fail_crop("Ctrl+R did not clear only R1, or undo did not restore left");
      } else if (crop_token(dumps[27].left) != crop_a || crop_token(dumps[27].right) != crop_c) {
        fail_crop("Ctrl+R changed R0");
      } else if (crop_token(dumps[28].left) != crop_a || crop_token(dumps[28].right) != crop_b) {
        fail_crop("undo Ctrl+R did not restore R1");
      } else if (crop_token(dumps[29].left) != crop_a || crop_token(dumps[29].right) != "") {
        fail_crop("swapped Ctrl+L did not clear only R1");
      } else if (crop_token(dumps[30].left) != crop_a || crop_token(dumps[30].right) != crop_c) {
        fail_crop("swapped Ctrl+L changed R0");
      } else if (crop_token(dumps[31].left) != "" || crop_token(dumps[31].right) != crop_b) {
        fail_crop("swapped Ctrl+R did not clear only logical left, or undo did not restore R1");
      } else if (crop_token(dumps[32].left) != crop_a || crop_token(dumps[32].right) != crop_b) {
        fail_crop("undo swapped Ctrl+R did not restore left");
      } else {
        std::printf("PASS crop-copy wired normalized Ctrl+Shift+L/R and Ctrl+L/R (A=%s A640=%s A160=%s B=%s C=%s D=%s)\n", crop_a.c_str(), crop_a_640.c_str(), crop_a_160.c_str(), crop_b.c_str(), crop_c.c_str(), crop_d.c_str());
      }
    }
  } else if (scenario == Scenario::VfrLoop) {
    // The final buffered frame lasts 326 ms. Its predecessor lasts only 40 ms.
    const auto times = copied_positions(output);

    const auto holds = std::count_if(times.begin(), times.end(), [](double pts) { return pts_near(pts, 2.28); });

    if (holds < 6 || std::count(times.begin(), times.end(), 0.0) < 6) {
      std::fprintf(stderr, "FAIL vfr-loop expected long holds on both sides of the wrap\n");
      exit_code = EXIT_FAILURE;
    }

#ifdef TEST_WRAP_SEEK
  } else if (captures_pictures(scenario)) {
    // Repeated pictures are fine. Every transition must advance exactly one.
    if (pictures.size() < 24) {
      std::fprintf(stderr, "FAIL %s presented only %zu distinct pictures\n", scenario_name(scenario), pictures.size());
      exit_code = EXIT_FAILURE;
    }

    for (size_t i = 0; i < pictures.size(); ++i) {
      if (pictures[i] != static_cast<int>(i)) {
        std::fprintf(stderr, "FAIL %s expected picture %zu, got %d\n", scenario_name(scenario), i, pictures[i]);
        exit_code = EXIT_FAILURE;
        break;
      }
    }
  } else if (scenario == Scenario::Fps || scenario == Scenario::FpsCatchup) {
    // Each slow pair takes eight iterations of at least 10 ms. Instrumentation
    // can lower both rates. Allow one partial pair at the sample boundary.
    double video = 0, ui = 0;

    if (std::sscanf(first_fps_label.c_str(), "Video/UI FPS: %lf/%lf", &video, &ui) != 2 || (slow_fps_test ? (video <= 0 || video > 13.5 || std::fabs(ui - 8 * video) > 9) : (std::fabs(video - 25) > 3 || std::fabs(ui - video) > 3))) {
      std::fprintf(stderr, "FAIL %s unexpected video/UI rates '%s'\n", scenario_name(scenario), first_fps_label.c_str());
      exit_code = EXIT_FAILURE;
    }
  } else if (scenario == Scenario::FailedUndo || scenario == Scenario::FailedRestore) {
    const auto times = copied_positions(output);
    const auto dumps = parse_display_filters(output);

    if (fail_seek.load() || dumps.size() != 2 || crop_token(dumps[0].left).empty() || !crop_token(dumps[1].left).empty() || dumps[1].visual_left != "320x180" || dumps[1].visual_right != "320x180" || times.size() != 3 ||
        times[0] != times[1] || !pts_near(times[2], times[1] + 0.040)) {
      std::fprintf(stderr, "FAIL failed undo did not rebuild the held frame and advance one picture\n");
      exit_code = EXIT_FAILURE;
    }
#endif
  } else if (scenario == Scenario::InteractiveCrop) {
    const std::vector<FilterDump> dumps = parse_display_filters(output);
    print_filter_dumps(dumps);

    auto fail_crop = [&](const char* message) {
      std::fprintf(stderr, "FAIL interactive-crop: %s\n", message);
      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());

      exit_code = EXIT_FAILURE;
    };

    // dump 0 initial
    // dump 1 after refused Shift+B
    // dump 2 after Shift+L
    // dump 3 after Backspace
    // dump 4 after refused Shift+R
    // dump 5 after Swap + refused Shift+L
    constexpr size_t kExpectedDumps = 6;

    if (dumps.size() < kExpectedDumps) {
      fail_crop("expected 6 Shift+X filter dumps");
    } else if (output.find("Cannot apply crop: post-filters change spatial coordinates") == std::string::npos) {
      fail_crop("Shift+B did not notify that post-filters change spatial coordinates");
    } else if (output.find("Cannot crop right: post-filters change spatial coordinates") == std::string::npos) {
      fail_crop("Shift+R did not notify using the visual right side");
    } else if (output.find("Cannot crop left: post-filters change spatial coordinates") == std::string::npos) {
      fail_crop("swapped Shift+L did not notify using the visual left side");
    } else {
      const std::string left0 = crop_token(dumps[0].left);
      const std::string right0 = crop_token(dumps[0].right);

      const std::string left_b = crop_token(dumps[1].left);
      const std::string right_b = crop_token(dumps[1].right);
      const std::string left_l = crop_token(dumps[2].left);
      const std::string right_l = crop_token(dumps[2].right);

      const std::string left_undo = crop_token(dumps[3].left);
      const std::string right_undo = crop_token(dumps[3].right);

      const std::string left_r = crop_token(dumps[4].left);
      const std::string right_r = crop_token(dumps[4].right);

      const std::string left_swap = crop_token(dumps[5].left);
      const std::string right_swap = crop_token(dumps[5].right);

      if (left0 != "" || right0 != "") {
        fail_crop("initial filters already contained an application crop");
      } else if (left_b != "" || right_b != "") {
        fail_crop("Shift+B changed a crop state when one side is unsupported");
      } else if (dumps[1].left != dumps[0].left || dumps[1].right != dumps[0].right) {
        fail_crop("Shift+B changed filter chains");
      } else if (left_l != "crop=120:80:20:20") {
        fail_crop("Shift+L did not emit crop=120:80:20:20 in 320x180 crop-space");
      } else if (left_l == "crop=60:40:10:10") {
        fail_crop("Shift+L used dest-space 160x90 instead of crop-space");
      } else if (dumps[2].left.find("scale=160:90") == std::string::npos) {
        fail_crop("Shift+L lost the post-scale filter");
      } else if (right_l != "") {
        fail_crop("Shift+L changed the unsupported right crop");
      } else if (left_undo != "" || right_undo != "") {
        fail_crop("Backspace did not restore the pre-Shift+L crop state");
      } else if (left_r != "" || right_r != "") {
        fail_crop("Shift+R changed crop state on an unsupported right");
      } else if (left_swap != "" || right_swap != "") {
        fail_crop("swapped Shift+L changed crop state");
      } else {
        std::printf("PASS interactive-crop post-scale Shift+L and atomic Shift+B\n");
      }
    }
  } else if (scenario == Scenario::DynamicSwap) {
    const std::vector<FilterDump> dumps = parse_display_filters(output);

    auto fail_dynamic = [&](const char* message) {
      std::fprintf(stderr, "FAIL dynamic-swap: %s\n", message);

      for (size_t i = 0; i < dumps.size(); ++i) {
        std::fprintf(
            stderr,
            "dump %zu: aspect=%s swapped=%s window=%s content=%s ref_dar=%s visual_left=%s visual_right=%s\n",
            i,
            dumps[i].aspect.c_str(),
            dumps[i].swapped.c_str(),
            dumps[i].window.c_str(),
            dumps[i].content.c_str(),
            dumps[i].ref_dar.c_str(),
            dumps[i].visual_left.c_str(),
            dumps[i].visual_right.c_str());
      }

      std::fprintf(stderr, "captured stdout:\n%s\n", output.c_str());
      exit_code = EXIT_FAILURE;
    };

    if (dumps.size() < 2) {
      fail_dynamic("expected Shift+X dumps before and after Swap");
    } else if (output.find(" hdr_output=") != std::string::npos) {
      fail_dynamic("SDR display state included HDR fields");
    } else {
      const FilterDump& before = dumps[0];
      const FilterDump& after = dumps[1];

      WindowSize window_before{};
      WindowSize window_after{};
      ContentViewport content_before{};
      ContentViewport content_after{};
      int dar_before_num = 0;
      int dar_before_den = 0;
      int dar_after_num = 0;
      int dar_after_den = 0;

      const bool window_ok = parse_window_size(before.window, &window_before) && parse_window_size(after.window, &window_after);
      const bool content_ok = parse_content_viewport(before.content, &content_before) && parse_content_viewport(after.content, &content_after);
      const bool dar_ok = parse_dar(before.ref_dar, &dar_before_num, &dar_before_den) && parse_dar(after.ref_dar, &dar_after_num, &dar_after_den);

      const ContentViewport pillar_43 = window_ok ? viewport_for_aspect(window_before, 4.0F / 3.0F) : ContentViewport{};

      if (before.aspect != "dynamic" || after.aspect != "dynamic") {
        fail_dynamic("Shift+X did not report aspect=dynamic");
      } else if (before.swapped != "false" || after.swapped != "true") {
        fail_dynamic("Swap did not report swapped=false then swapped=true");
      } else if (before.visual_left != "320x240" || before.visual_right != "640x360") {
        fail_dynamic("pre-Swap visual sizes were not 4:3 left (320x240) and 16:9 right (640x360)");
      } else if (after.visual_left != before.visual_right || after.visual_right != before.visual_left) {
        fail_dynamic("Swap did not exchange visual_left/visual_right");
      } else if (!dar_ok) {
        fail_dynamic("Shift+X did not report ref_dar");
      } else if (!dar_equals(dar_before_num, dar_before_den, 4, 3)) {
        fail_dynamic("Dynamic reference was not the original left 4:3 input");
      } else if (dar_equals(dar_after_num, dar_after_den, 16, 9)) {
        fail_dynamic("Dynamic followed the visually-left 16:9 input after Swap");
      } else if (!dar_equals(dar_after_num, dar_after_den, 4, 3)) {
        fail_dynamic("Swap changed the Dynamic reference away from the original left 4:3 input");
      } else if (!window_ok || window_before.w != window_after.w || window_before.h != window_after.h) {
        fail_dynamic("Swap changed the OS window size");
      } else if (!(window_before.w * 3 > window_before.h * 4)) {
        fail_dynamic("window is not wider than 4:3, so letterboxing would not show a 16:9 policy change");
      } else if (!content_ok || !same_viewport(content_before, content_after)) {
        fail_dynamic("Swap changed the letterbox viewport");
      } else if (!same_viewport(content_before, pillar_43)) {
        fail_dynamic("letterbox viewport is not the 4:3 pillarbox of the original left input");
      } else {
        std::printf("PASS dynamic-swap kept ref_dar=%s and content=%s after Swap (window=%s)\n", before.ref_dar.c_str(), before.content.c_str(), before.window.c_str());
      }
    }
  }

  if (exit_code == EXIT_SUCCESS) {
    std::printf("PASS VideoCompare returned without throwing\n");
  }

  return exit_code;
}

void print_usage(const char* argv0) {
  std::fprintf(stderr, "usage:\n");
  std::fprintf(stderr, "  %s baseline LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s event-injection LEFT RIGHT0 RIGHT1\n", argv0);
  std::fprintf(stderr, "  %s frame-metrics LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s hdr-frame-metrics HLG PQ\n", argv0);
  std::fprintf(stderr, "  %s hdr-sequence-metrics HLG PQ\n", argv0);
  std::fprintf(stderr, "  %s metrics-window REF TEST\n", argv0);
  std::fprintf(stderr, "  %s hdr-perceptual REF TEST\n", argv0);
  std::fprintf(stderr, "  %s hdr-vmaf REF TEST\n", argv0);
  std::fprintf(stderr, "  %s simplevqa REF TEST\n", argv0);
  std::fprintf(stderr, "  %s high-dpi-input LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s seek LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s still-seek LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s startup-still-seek LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s pipe-seek LEFT RIGHT [RIGHT2]\n", argv0);
  std::fprintf(stderr, "  %s seek-sync LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s clipboard-seek LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s sync-mismatch LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s seek-auto-fps LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s seek-precision LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s seek-shift LEFT RIGHT [RIGHT2]\n", argv0);
  std::fprintf(stderr, "  %s multi-right-sync LEFT RIGHT0 RIGHT1\n", argv0);
  std::fprintf(stderr, "  %s quantized-sync LEFT RIGHT0 RIGHT1\n", argv0);
  std::fprintf(stderr, "  %s mixed-rate-keyframes LEFT RIGHT0 RIGHT1\n", argv0);
  std::fprintf(stderr, "  %s shift-across-tab LEFT RIGHT0 RIGHT1\n", argv0);
  std::fprintf(stderr, "  %s empty-crop LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s time-shift-sync LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s shared-decoder-eof INPUT\n", argv0);
  std::fprintf(stderr, "  %s unequal-duration-loop LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s frame-navigation LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s startup-forward-seek LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s startup-keyframe LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s keyframe-navigation LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s keyframe-navigation-eof LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s keyframe-navigation-eof-recovery LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s keyframe-navigation-gop25 LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s keyframe-navigation-asymmetric LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s buffer-forward-only LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s buffer-pingpong LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s seek-burst-forward LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s seek-burst-mixed LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s crop-copy LEFT RIGHT0 RIGHT1 RIGHT2\n", argv0);
  std::fprintf(stderr, "  %s interactive-crop LEFT RIGHT\n", argv0);
  std::fprintf(stderr, "  %s dynamic-swap LEFT RIGHT\n", argv0);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    print_usage(argv[0]);
    return EXIT_FAILURE;
  }

  const std::string name = argv[1];
  std::vector<std::string> files;

  for (int i = 2; i < argc; ++i) {
    files.push_back(argv[i]);
  }

  try {
    if (name == "baseline") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::Baseline, files);
    }

    if (name == "frame-metrics" && files.size() == 2) {
      return run_scenario(Scenario::FrameMetrics, files);
    }
    if (name == "hdr-sequence-metrics" && files.size() == 2) {
      return run_scenario(Scenario::HdrSequenceMetrics, files);
    }
    if (name == "simplevqa" && files.size() == 2) {
      return run_scenario(Scenario::SimpleVqa, files);
    }
    if (name == "metrics-window" && files.size() == 2) {
      return run_scenario(Scenario::MetricWindow, files);
    }
    if (name == "hdr-perceptual" && files.size() == 2) {
      return run_scenario(Scenario::HdrPerceptual, files);
    }
    if (name == "hdr-vmaf" && files.size() == 2) {
      return run_scenario(Scenario::HdrVmaf, files);
    }
    if (name == "hdr-frame-metrics" && files.size() == 2) {
      return run_scenario(Scenario::HdrFrameMetrics, files);
    }

    if (name == "event-injection") {
      if (files.size() != 3) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::EventInjection, files);
    }

    if (name == "high-dpi-input") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::HighDpiInput, files);
    }

    if (name == "pipe-seek" && (files.size() == 2 || files.size() == 3)) {
      return run_scenario(Scenario::PipeSeek, files);
    }

    if (name == "seek") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::Seek, files);
    }

    if (name == "seek-sync") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::SeekSync, files);
    }

    if (name == "clipboard-seek") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::ClipboardSeek, files);
    }

    if (name == "still-seek" || name == "startup-still-seek") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(name == "still-seek" ? Scenario::StillSeek : Scenario::StartupStillSeek, files);
    }

    if (name == "sync-mismatch" || name == "seek-auto-fps") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(name == "sync-mismatch" ? Scenario::SyncMismatch : Scenario::SeekAutoFps, files);
    }

    if (name == "seek-shift" && (files.size() == 2 || files.size() == 3)) {
      return run_scenario(Scenario::SeekShift, files);
    }
    if (name == "seek-precision" && files.size() == 2) {
      return run_scenario(Scenario::SeekPrecision, files);
    }

    if (name == "mixed-rate-keyframes" && files.size() == 3) {
      return run_scenario(Scenario::MixedRateKeyframes, files);
    }
    if (name == "shift-across-tab" && files.size() == 3) {
      return run_scenario(Scenario::ShiftAcrossTab, files);
    }
    if (name == "empty-crop" && files.size() == 2) {
      return run_scenario(Scenario::EmptyCrop, files);
    }
    if (name == "quantized-sync" && files.size() == 3) {
      return run_scenario(Scenario::QuantizedSync, files);
    }

    if (name == "multi-right-sync") {
      if (files.size() != 3) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::MultiRightSync, files);
    }

    if (name == "time-shift-sync" && files.size() == 2) {
      return run_scenario(Scenario::TimeShiftSync, files);
    }
    if (name == "shared-decoder-eof" && files.size() == 1) {
      return run_scenario(Scenario::SharedDecoderEof, {files[0], files[0]});
    }
    if (name == "unequal-duration-loop" && files.size() == 2) {
      return run_scenario(Scenario::UnequalDurationLoop, files);
    }

    if (name == "frame-navigation") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::FrameNavigation, files);
    }

    if (name == "startup-forward-seek" || name == "startup-keyframe") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(name == "startup-forward-seek" ? Scenario::StartupForwardSeek : Scenario::StartupKeyframe, files);
    }

    if (name == "keyframe-navigation") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::KeyframeNavigation, files);
    }

    if (name == "keyframe-navigation-eof" || name == "keyframe-navigation-eof-recovery") {
      if (files.size() != 2 && !(name == "keyframe-navigation-eof-recovery" && files.size() == 3)) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(name == "keyframe-navigation-eof" ? Scenario::KeyframeNavigationEof : Scenario::KeyframeNavigationEofRecovery, files);
    }

    if (name == "keyframe-navigation-gop25") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::KeyframeNavigationGop25, files);
    }

    if (name == "keyframe-navigation-asymmetric") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::KeyframeNavigationAsymmetric, files);
    }

    if (name == "keyframe-navigation-union-time-shift") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::KeyframeNavigationUnionTimeShift, files);
    }

    if (name == "buffer-forward-only") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::BufferForwardOnly, files);
    }

    if (name == "buffer-pingpong") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::BufferPingPong, files);
    }

    if (name == "seek-burst-forward") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::SeekBurstForward, files);
    }

    if (name == "seek-burst-mixed") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::SeekBurstMixed, files);
    }

    if (name == "crop-copy") {
      if (files.size() != 4) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::CropCopy, files);
    }

    if (name == "vfr-loop" && files.size() == 2) {
      return run_scenario(Scenario::VfrLoop, files);
    }

#ifdef TEST_WRAP_SEEK
    if (name == "pictures-difference" && files.size() == 2) {
      return run_scenario(Scenario::PicturesDifference, files);
    }
    if ((name == "pictures-filtered" || name == "pictures-native") && files.size() == 2) {
      return run_scenario(name == "pictures-filtered" ? Scenario::PicturesFiltered : Scenario::PicturesNative, files);
    }
    if ((name == "fps" || name == "fps-catchup") && files.size() == 2) {
      return run_scenario(name == "fps" ? Scenario::Fps : Scenario::FpsCatchup, files);
    }
    if ((name == "failed-undo" || name == "failed-restore") && files.size() == 2) {
      return run_scenario(name == "failed-undo" ? Scenario::FailedUndo : Scenario::FailedRestore, files);
    }
#endif

    if (name == "interactive-crop") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::InteractiveCrop, files);
    }

    if (name == "dynamic-swap") {
      if (files.size() != 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
      }

      return run_scenario(Scenario::DynamicSwap, files);
    }
  } catch (const std::exception& exception) {
    std::fprintf(stderr, "FAIL %s\n", exception.what());
    return EXIT_FAILURE;
  }

  print_usage(argv[0]);

  return EXIT_FAILURE;
}
