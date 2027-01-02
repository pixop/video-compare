#define SDL_MAIN_HANDLED
#include "config.h"
#include "display.h"
#include "frame_metadata.h"
#include "hdr_native_fp16_upload.h"
#include "metrics_jobs.h"
#include "row_workers.h"
extern "C" {
#include <libavutil/intreadwrite.h>
}
#include <algorithm>
#include <array>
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

void key(Display& display, SDL_Keycode keycode, SDL_Keymod mod = SDL_KMOD_NONE, bool repeat = false) {
  SDL_Event event{};
  event.type = SDL_EVENT_KEY_DOWN;
  event.key.key = keycode;
  event.key.mod = mod;
  event.key.repeat = repeat;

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

using Scores = std::array<double, 3>;  // PU21, native PQ estimate, HLG estimate in original source order

Scores exercise_preview(hdr_output::Mode mode, const char* worker, bool nr) {
  SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
  SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_OVERRIDE);

  const std::string l = "preview-pq-" + std::to_string(std::random_device{}());
  const std::string r = "preview-hlg-" + std::to_string(std::random_device{}());
  constexpr int width = 320, height = 180;
  const hdr_color::ReferenceLevels first{100, hdr_color::HlgReference(600)};

  const hdr_color::ReferenceLevels second{203, hdr_color::HlgReference(1000)};
  const hdr_output::Inputs inputs{{1.5F, first}, {{2, first}, {0.75F, second}}};
  Display display(
      0,
      Display::Mode::Split,
      false,
      {},
      false,
      false,
      1,
      {},
      Display::AspectLockMode::Off,
      Display::AspectViewMode::Stretch,
      true,
      true,
      false,
      false,
      ConversionFit::Stretch,
      {width, height},
      width,
      height,
      1,
      1,
      false,
      false,
      l + ".mkv",
      r + ".mkv",
      inputs,
      2,
      {mode, -0.5F},
      worker ? MetricShortcuts::FrameAndSequence : MetricShortcuts::FrameOnly);

  using Request = Display::MetricsRequest;

  const auto check_shortcut = [&](SDL_Keymod mod, Request expected) {
    key(display, SDLK_M, mod);
    check(display.metrics_request() == expected, "wrong measurement shortcut");

    display.clear_metrics_request();
    key(display, SDLK_M, mod, true);
    check(display.metrics_request() == (worker ? Request::None : Request::Frame), "wrong measurement key repeat behavior");

    display.clear_metrics_request();
  };

  check_shortcut(SDL_KMOD_NONE, Request::Frame);
  check_shortcut(SDL_KMOD_CTRL, worker ? Request::Buffer : Request::Frame);
  check_shortcut(SDL_KMOD_ALT, worker ? Request::Capture : Request::Frame);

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
      for (int c = 0; c < width * 3; ++c) {
        AV_WL16(f->data[0] + y * f->linesize[0] + 2 * c, f == left.get() ? 38060 : 49151);
      }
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

  // Drive the same key and Jobs path as the player. The test peer inspects
  // every submitted byte. check-pixvqa-playback uses the real CPU scorer.
  VideoCompareConfig config;
  config.native_hdr = config.use_10_bpc = true;
  config.left.hdr = inputs.left;

  for (const auto& input : inputs.right) {
    InputVideo right_input;
    right_input.hdr = input;

    config.right_videos.push_back(right_input);
  }

  std::unique_ptr<metrics::Jobs> jobs;

  if (worker) {
    config.verbose = true;
    config.metrics = metrics::parse({nr ? "pu21-psnr,nr" : "pu21-psnr"}, {"roi=full"}, {}, {worker});

    jobs = std::make_unique<metrics::Jobs>(config, display, [&](const Side& side, size_t) {
      const auto* frame = side == LEFT ? left.get() : right.get();

      return metrics::BufferView{frame, 1, frame->pts, 40000, 1, 0};
    });

    jobs->update(true, true, false);
  }

  int serial = 0;

  auto score = [&](size_t index) {
    const bool swapped = display.get_swap_left_right();
    const auto* a = swapped ? right.get() : left.get();
    const auto* b = swapped ? left.get() : right.get();

    jobs->input(index, false, false);
    jobs->displayed(0, a, b, 40000);

    const auto expected = "PixVQA #" + std::to_string(++serial) + " reference=" + (swapped ? "right-" + std::to_string(index + 1) : "left");
    std::ostringstream capture;

    auto* out = std::cout.rdbuf(capture.rdbuf());

    key(display, SDLK_M);

    const auto start = SDL_GetTicks();

    while (capture.str().find(expected) == std::string::npos && SDL_GetTicks() - start < (nr ? 105000u : 5000u)) {
      jobs->input(index, false, false);
      SDL_Delay(1);
    }

    std::cout.rdbuf(out);

    const auto report = capture.str();
    check(report.find(expected) != std::string::npos, "lost visual reference in preview");
    check(report.find(index ? "hlg(1000nits" : "hlg(600nits") != std::string::npos, "wrong HLG reference in preview");
    check(report.find(index ? "gain=0.75" : "gain=2") != std::string::npos, "lost per-input gain");

    const auto pos = report.find("pu21-psnr=");
    check(pos != std::string::npos && report.find("unavailable") == std::string::npos, "no PU21 result");

    Scores scores{std::stod(report.substr(pos + 10)), 0, 0};

    if (nr) {
      auto estimate = [&](bool visual_left, const std::string& label) {
        const std::string name = visual_left ? "cvqa-hdr-nr[left]=" : "cvqa-hdr-nr[right]=";
        const auto start_pos = report.find(name);
        check(start_pos != std::string::npos, "missing independent estimate");

        const auto value_start = start_pos + name.size();
        const auto annotation = report.find("effective=pq" + label, value_start);
        const auto next = report.find(" cvqa-hdr-nr[", value_start);

        check(annotation < next && report.find("(single-frame estimate)", annotation) < next, "wrong CVQA transfer or peak");

        return std::stod(report.substr(value_start));
      };

      scores[1] = estimate(!swapped, " ");
      scores[2] = estimate(swapped, index ? " (HLG → PQ, 1000 nits)" : " (HLG → PQ, 600 nits)");
      check(report.find("mos=") == std::string::npos, "MOS conversion on a single frame");
    }

    return scores;
  };

  Scores baseline{};

  if (worker) {
    baseline = score(0);
    key(display, SDLK_N);
    key(display, SDLK_0);
    key(display, SDLK_Z);

    check(display.possibly_refresh(left.get(), right.get(), "1/1", 40000), "refresh with preview adjustments");
    check(score(0) == baseline, "exposure, difference or magnifier changed submitted pixels");

    key(display, SDLK_B);
    key(display, SDLK_0);

    // Exercise the native FP16 upload kernel even on an SDR-only CI host.
    std::vector<uint16_t> fp16(width * height * 4);
    RowWorkers workers(2);
    hdr_native_fp16_upload::UploadContext ctx;
    ctx.row_workers = &workers;
    ctx.levels = display.displayed_hdr_levels();

    hdr_native_fp16_upload::convert_split(*left, *right, width / 2, fp16.data(), width * 8, ctx, false);
    check(fp16[0] != 0 && score(0) == baseline, "native conversion changed the analysis frames");
  }

  display.set_num_right_videos(2);
  key(display, SDLK_S);

  if (worker) {
    check(score(0) == baseline, "swap changed the score");
  }

  check(display_state(display).find("swapped=true right=1 hdr_output=sdr exposure=-0.5EV gain_left=1.5 gain_right=2 ") != std::string::npos, "swap keeps input gains");

  key(display, SDLK_TAB);

  if (worker) {
    const auto second_scores = score(1);
    check(second_scores[0] != baseline[0], "second rendition used stale HLG levels");

    if (nr) {
      check(baseline[1] != baseline[2] && baseline[1] == second_scores[1] && second_scores[1] == second_scores[2], "CVQA scores did not follow HLG rendering or native PQ changed");
    }
  }

  check(
      display_state(display).find("swapped=true right=2 hdr_output=sdr exposure=-0.5EV gain_left=1.5 gain_right=0.75 sdr_white=100:203 hlg_peak=600:1000 hlg_gamma=1.10682:1.2") != std::string::npos,
      "Tab selects the active right input in file order");

  auto levels = display.displayed_hdr_levels();
  check(levels.left.sdr_white_nits == 203 && levels.right.sdr_white_nits == 100 && levels.left.hlg.peak_nits() == 1000 && levels.right.hlg.peak_nits() == 600, "swapped reference levels");

  key(display, SDLK_S);
  levels = display.displayed_hdr_levels();
  check(levels.left.sdr_white_nits == 100 && levels.right.sdr_white_nits == 203 && levels.left.hlg.peak_nits() == 600 && levels.right.hlg.peak_nits() == 1000, "restored reference levels");

  return baseline;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    using hdr_output::Mode;

    hdr_output::NativeHdrStatus status;
    status.output_hdr_capable = true;
    check(!status.use_native_texture(Mode::Auto) && status.use_native_texture(Mode::Native), "HDR loss must switch only automatic output");

    status.display_hdr_enabled = true;
    check(status.use_native_texture(Mode::Auto) && !status.use_native_texture(Mode::Sdr), "HDR return must respect forced SDR output");

    const auto normal = overlay::preview_colors(1), boosted = overlay::preview_colors(2);
    check(normal.text_mod < boosted.text_mod && boosted.text_mod < 255, "preview text boost must retain highlight headroom");

    const auto* worker = argc >= 2 ? argv[1] : nullptr;
    const bool nr = argc == 3 && std::string(argv[2]) == "--nr";

    const auto automatic = exercise_preview(Mode::Auto, worker, nr);
    check(automatic == exercise_preview(Mode::Sdr, worker, nr), "output selection changed frame scores");

    std::puts("test_hdr_preview_display: OK");
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
}
