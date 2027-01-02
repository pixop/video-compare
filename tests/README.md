# Unit tests

Headless regression suite (also run by GitHub Actions on Linux, macOS, and Windows):

```sh
make check
```

By default, `make check` uses four jobs to build and run independent tests. Use `make -j2 check` to limit concurrency or `make check CHECK_JOBS=1` for a serial run. On failure, Make reports the failing target immediately, stops scheduling new tests and waits for running jobs to finish.

The suite also runs `tests/check_input_options.sh` against the built executable to check per-input options, omitted sides, malformed values and right-file overrides before playback.

One suite:

```sh
make check-one TEST=zoom_transform
```

Other targets (not part of `check`):

- `make test` — GUI smoke: `video-compare` plus screenshots.
- `make integration` — real `VideoCompare` compare loop under SDL dummy/software. Uses ffmpeg-generated clips and the existing JPEG stills. Needs the `ffmpeg` CLI.
- `make stress` — same binary as integration. Runs `seek-burst-forward` and `seek-burst-mixed` on longer GOP-1 clips, 20 times each by default (`STRESS_RUNS=100 make stress`). Not part of `integration` either.

The [build and test workflow](../.github/workflows/build.yml) runs one job per platform on Ubuntu 26.04, macOS 26 (Apple Silicon) and Windows Server 2025. Each job builds the player and integration harness together with `DEBUG_FLAGS=-g0`. The harness links the same application objects with its own test entry point in place of `main.o`. Local builds retain the `-g3` default.

Each job strips the player before `make check`, so the CLI tests exercise the executable uploaded as the build artifact. Integration runs after upload. On release tags, the Windows draft release waits for all three jobs to pass.

The [Linux setup action](../.github/actions/setup-linux/action.yml) installs Ubuntu's `libsdl3-dev` and `libsdl3-ttf-dev` packages. It pins the FFmpeg 9.1 headers, libraries and CLI together because Ubuntu's FFmpeg 8.0.1 fails the HDR YUV color check.

Windows caches the installed GCC, binutils and native Make in `C:/msys64/ucrt64`. A cache miss triggers an MSYS2 update and a fresh toolchain installation. On a hit, MSYS2 installs only the shell tools. Every run checks for UCRT64 GCC 16.2. Tests use the runner's Python.

[GitHub scopes caches by branch](https://docs.github.com/en/actions/reference/workflows-and-actions/dependency-caching#restrictions-for-accessing-a-cache), so a new branch may need a fresh installation. Bump the cache key in `build.yml` to refresh the compiler packages or pick up runtime fixes. When changing GCC versions, update both the key and version check.

Windows uses `USE_PINNED_WINDOWS_DEPS=1` for the Gyan FFmpeg and SDL versions in [windows_deps.mk](../windows_deps.mk). Native `mingw32-make` builds the binaries and runs the unit tests. MSYS2's `make` runs the longer integration recipe using the bundled FFmpeg CLI.

The Windows job copies `libgcc_s_seh-1.dll`, `libstdc++-6.dll` and `libwinpthread-1.dll` from the directory containing the active `g++`. It checks both executables and all three DLLs for x64 UCRT linkage and tests the stripped player with only Windows directories on `PATH`. SHA-256 checks compare the DLLs with the compiler's originals after copying and again before packaging the release ZIP.

`make integration` runs three groups of scenarios in parallel by default, both locally and in CI. The groups share read-only fixtures and print their logs in order after all three finish. Use `make integration INTEGRATION_PARALLEL=0` to run scenarios in sequence with live output.

`multi-right-sync` and `quantized-sync` disable simulated VSync on the dummy renderer so that only the player paces the comparison. Both check the displayed timestamp against elapsed time.

Integration scenarios (one fresh process each):

- `baseline`
- `event-injection`
- `seek` — checks relative seeks, recovery after seeking past EOF and a click with nearest-frame seeking disabled.
- `pipe-seek` — feeds MPEG-TS through FFmpeg's `pipe:0` on the left, right and inactive right. Checks that unsupported commands leave filters and frame history intact, then steps forward and resumes playback. Linux also checks the HUD warning and that no demuxer seek was attempted.
- `seek-sync` — checks both exported PNG picture numbers and the displayed timestamp after clicks, pasted timestamps and relative seeks. Covers midpoint ties, the next step, the last frame and recovery after a failed seek. Uses independent 25 fps encodes with different GOP lengths in MPEG-TS, MP4 and Matroska, plus 10-bit HEVC in Matroska when available.
- `still-seek` and `startup-still-seek` — verify that both still images and the displayed comparison can be saved after a forward seek. The startup case queues pause and seek before the first frame is displayed.
- `sync-mismatch` and `seek-auto-fps` — check both sides after a click, a paste and a forward step at native 25/30 and 24/23.976 fps, and with spatial filters around automatic 24 to 60 fps conversion.
- `seek-shift` — checks clicks, pasted timestamps, interactive +/− shifts and stepping with ±200 ms offsets on native 25/30 fps inputs, including both ends of the comparison and switching right videos with Tab. The multi-right case overrides the filter check for `setpts=PTS`.
- `seek-precision` — compares 24 fps MP4 and Matroska copies in both input orders. Checks a click and a paste where millisecond rounding would pick opposite sides of a midpoint, then steps forward and repeats the paste after a ten-frame shift.
- `multi-right-sync` — plays 30/25/25 and 60/30/25 fps inputs with automatic filters disabled. Switches the active right video during playback, seeks to zero by clicking the left edge, then checks that five steps advance all three inputs to 0.200 seconds. Repeats at 25 fps with ±19 ms offsets to catch post-seek rounding across a half-frame. The same test checks 25/30/25 fps with a millisecond Matroska clock at −10, 0 and +10 ms. On Linux it also checks the rendered HUD speed with a hidden 25 fps input.
- `quantized-sync` — checks real-time playback, matching right frames immediately after seeking and five steps later at 23.976, 24, 30, 60 and 120 fps. Exercises mixed MP4 and Matroska clocks and three Matroska inputs near half-frame offsets. Also compares 30 fps against 60 fps at x1/2 and checks the comparison clock on builds with SDL_ttf wrapping.
- `mixed-rate-keyframes` — checks three successive keyframe landings with 25/60/24 fps inputs and ±16 ms shifts.
- `shift-across-tab` — checks that a one-frame shift at 25 fps stays at 40 ms after switching to 60 fps and seeking.
- `empty-crop` — checks that a crop stops with a clear error if seeking succeeds but the filter produces no replacement frame.
- `time-shift-sync` — checks a negative offset combined with a 2× multiplier through a seek, a step, catch-up, a swap and a failed seek.
- `pictures-filtered` and `pictures-native` (Linux) — read numbered bars from the right image before SDL presents it. Check consecutive source pictures for 60 fps with a 200 fps right filter and native 24 vs 120 fps.
- `pictures-difference` (Linux) — checks that the difference view shows each numbered left picture at 60 fps even while the 24 fps right input holds a black frame.
- `fps` and `fps-catchup` (Linux) — check the X overlay at 25 fps and during forced slow playback with a 200 fps right filter. Idle polls must not count as redraws and catch-up time must count toward both rates.
- `shared-decoder-eof` — checks the last output frame of an fps filter fed by a shared decoder.
- `unequal-duration-loop` — verifies that automatic looping starts when the shorter input drains, in both input orders.
- `clipboard-seek` — checks millisecond and higher-precision timestamps and an absolute seek to zero.
- `frame-navigation`
- `startup-forward-seek` — queues pause and two Right presses before playback starts and verifies that both inputs land at two seconds.
- `startup-keyframe` — pauses and seeks before the first playback frame, steps forward once and checks that Ctrl+Shift+A returns to the first keyframe at zero.
- `buffer-forward-only`
- `buffer-pingpong`
- `vfr-loop` — checks the hold time of the last and first frames across a loop with varying frame durations.
- `keyframe-navigation-eof-recovery` — checks that a drained input, including a hidden right video, cannot block the previous keyframe command.
- `failed-undo` and `failed-restore` (Linux) — inject seek failures during 10-bit crop undo. Check both restored dimensions, the held timestamp and next step, or a controlled error if recovery also fails.
- `crop-copy` — Shift+L/R mouse crop, Ctrl+Shift+L/R, Ctrl+L/R visual-side clear, Backspace undo, and right-video selection through the real Display → VideoCompare → VideoFilterer path. Asserts `crop=` in the Shift+X filter dump, plus `swapped` / `right` / visual-size ownership across Swap. Uses 320×180 / 640×360 / 160×90 rights so copy is normalized, not pixel-identical.
- `interactive-crop` — isolated post-scale Shift+L plus atomic Shift+B. Left is 320×180 with `scale=160:90`; right is 320×180 with `hflip`. Asserts the application `crop=` is in 320×180 crop-space (not the 160×90 dest), Backspace restores it, and Shift+B / unsupported visual-side crops change neither side.
- `dynamic-swap` — 320×240 (4:3) left and 640×360 (16:9) right with Dynamic. The shared canvas is 16:9, so the content viewport pillarboxes to the original left input. Shift+X before and after visual Swap (`S`) must keep `ref_dar` at 4:3 and the same letterbox; following the visually-left side would switch the reference and viewport to 16:9.

The integration target also runs `test_seek_decoder` with packet timestamps removed to check that synthetic timestamps keep advancing across keyframes. It runs `test_video_filterer` with 25 and 30000/1001 fps clips. It checks the source picture and timestamp of every filtered frame through EOF, both at zero and with a 20 ms stream start. A second pass discards the first four output pictures during seek recovery and checks that HLG color tags survive a filter that clears them.

Adding a unit test:

- `check` picks up `tests/test_*.cpp` automatically.
- Integration is `tests/integration_video_compare.cpp`, so that wildcard skips it.
- Header-only tests need no makefile change.
- Tests that link production objects or FFmpeg declare those extras in `tests/tests.mk`, included by the root makefile.
- Production headers are included as `"foo.h"` via `-Isrc`.

What `check` covers:

- **Timing and timestamps** — signed time shifts, millisecond rounding, long time origins, clipboard precision and nearest-frame boundaries for mixed rates.
- **Still-image detection** — checks that a seek interrupting the first decode leaves the input unclassified. Covers repeated timestamps, a seek to the final picture and a complete read from a nonzero stream start.
- **Split texture uploads** — compare cached and full uploads pixel by pixel at 8 and 10 bits. With the pictures held still, the expected uploaded area is the initial canvas plus the columns crossed by the slider.
- **Frame metadata** — effective DAR from width/height × SAR. Invalid SAR → 1:1. Non-positive dims → unavailable.
- **Conversion geometry** — native centering (odd extra pixels land on the right/bottom); oversized native content → empty rect; stretch fill-rect; crop mapping for inside / partial / padding-only selections; canvas-point mapping; stretch 1px selection → min 2×2 crop.
- **Format converter** — native RGB24 / RGB48LE placement (odd horizontal offsets, padded canvases and negative source strides); src==canvas; mid-stream src growth that still fits; overflow errors; stretch fill.
- **Zoom transform** — the layout-space cursor or stack seam stays put for Split / HStack / VStack (letterboxed and pillarboxed windows, pan-then-zoom, keyboard 5/6/7 seam focals, zoom-out, repeated steps). Uses the same helpers as `Display::compute_relative_move_offset`, `update_move_offset`, `compute_zoom_rect`, `video_to_zoom_space`, and `window_to_video_position`. HStack/VStack zoom from the single-frame center while keeping those layout-space focals. `./tests/test_zoom_transform --pre-fix` replays the old layout-center origin; it is not a production API.
- **Window fit** — unmodified `W` sizes the logical window to the current content viewport times zoom for Split / HStack / VStack, including letterboxed aspect modes and high-DPI drawable scales, then centers that size in the usable bounds of the display chosen before the resize (same frame/title offset as `-W`). Zoom 1 with a filled window is a size no-op; pan is recentered and zoom returns to 1. Targets larger than that display scale down uniformly and still end at zoom 1. Shift+W / Ctrl+W / Ctrl+Shift+W stay on their commands. Alt+W and Cmd/GUI+W do nothing. A maximized window is restored, then fitted. Native fullscreen and a borderless desktop-sized surface ignore the fit and leave zoom/pan unchanged. If usable bounds cannot be read, the notification does not claim the window was centered.
- **Video filter state** — crop-only copy follows visual sides (Ctrl+Shift+L copies visual-left crop to the right-side video(s): all logical rights when unswapped, only the visual right / logical left after Swap; Ctrl+Shift+R copies visual-right crop to visual left), including after Swap; Ctrl+L/R clear only the video on that visual side (logical left / selected right when unswapped; selected right / logical left after Swap) and Backspace restores that concrete side; a no-op clear does not push history; a pending copy or interactive crop keeps the Swap state and right index from commit/keypress, not a later live Display state; source/destination crop independence after copy; copy maps the source crop through normalized edges into each destination's crop-space size (same-size identity, exact 2x, downscale, non-integer rounding, different aspect, disabled source, in-bounds); a destination whose post-filter output is smaller still maps in crop-space, not that output size; `map_display_rect_to_crop_space` inverts dest selections through the current crop extent into crop-space (identity when dest equals the extent, post-scale 25–75%, existing crop plus post-scale, anisotropic resize, edge rounding, min 2×2, extent/crop-space clamps); Backspace undoes only the last crop operation (left-only, current-right-only, both, left-to-all-right-videos restoring distinct previous right states, right-to-left, LIFO sequence, empty no-op); undo uses the concrete sides from the original operation after later Swap or selection changes; Shift+L under Swap snapshots that right index; true no-ops do not consume an undo step; swapped Ctrl+Shift+L records only the visual right; partial Ctrl+Shift+L undo restores only the videos that changed; no-right copy is a no-op; `compose_filters` serialization used by Shift+X (`copy` when empty); linear filter-instance counting for crop-space walks; display-state quoting; Shift+X `swapped` / user-facing `right` mapping that does not exchange logical `filters_left/right`; selected-right index clamping.
- **Video filterer** — `crop_space_from_configured_chain` is the pre-crop insertion size on a real libavfilter graph: same value with crop enabled or disabled; a spatial post-filter changes dest but not crop-space; a spatial / transpose pre-filter does change crop-space; normalized copy uses that crop-space, not post-filter output. Post-crop interactive-crop classification (`scale`/`zscale`/`format`/`setsar` supported; `hflip`/`transpose`/`pad`/user `crop` unsupported; unknown same-size permitted; unknown dimension-changing and non-linear graphs refused) is exercised through the VideoFilterer-owned helper; app crop on/off does not change the result; pre-`transpose=clock` crop-space is 1080×1920.
- **Per-video reference levels** — `test_hdr_playback` covers simultaneous SDR whites and HLG peaks, including partial uploads. `test_hdr_difference` checks identical signal codes at different reference levels. `test_hdr_preview_display` checks swaps and right-input selection.
- **SDR inputs in HDR mode** — `test_hdr_metadata` checks transfer overrides, gamut defaults and rejected color tags. `test_hdr_color` covers BT.2020 SDR, gamma 2.2, linear light and P3-D65 with independent RGB references, per-input whites and scRGB upload. Scope, preview, PNG and readout tests exercise the same paths.
- **HLG reference peak** — `test_hdr_color` checks both BT.2100 system gamma formulas, their boundaries, black, neutral gray, saturated red, gain and FP16 upload. The preview, scope, readout, metrics and PNG tests also exercise custom peaks. See the [luminance patterns](../patterns/README.md#luminance) for an interactive check.
- **HDR scope channels** — `test_hdr_scope_channels` checks PQ and HLG primary colors, SDR reference white and derived PQ, Y′CbCr levels, B′/R′ axes, component selection, clipping, native padding and the shared histogram/waveform scan. It compares all three waveform layouts against individual channels. The resize and lifecycle tests cover channel placement, overlay colors, clipping warnings and F1–F3 toggles. Run `./tests/test_hdr_scope_channels --benchmark` to time all three scopes together on pairs of 1080p and 4K PQ and HLG frames. Append `stack`, `parade` or `overlay` to override the layouts. Each median covers 31 jobs after four warmups, excluding decoding and SDL presentation.
- **Scope color mode** — `--scope-color-mode` parsing (omitted defaults, a single value for every scope, empty and missing positions, invalid values, more than three fields) and the planar format plus filter options each scope receives at 8-bit and 10-bit. Real histogram, vectorscope, and waveform graphs check the negotiated input pixel format and that the intended components are displayed, including existing FFmpeg filter options. YUV-only waveform modes (`flat`, `chroma`, `aflat`, `xflat`, `yflat`) are checked to convert an RGB input.

Font selection tests cover forced embedded fonts, custom-file open/error formatting, UTF-8 well-formedness and glyph coverage, and Auto mode choosing Source Code Pro vs Sarasa from the two video labels.

## Manual / generated-stream checks

These exercise the real pipeline. Generate clips with ffmpeg as needed.

- Mid-stream `720×480 SAR 8:9` → `SAR 1:1`, with auto-filters on and with `--disable-auto-filters`: Dynamic letterboxes; OS window size stays put; Original is unchanged.
- `1920×1080` → `1280×720`: Dynamic does not change letterboxing (DAR remains 16:9).
- Crop `1920×1080` → `1440×1080`: Dynamic becomes 4:3 after that frame is shown.
- `-x dynamic` startup: window is sized to the shared canvas; the first anamorphic reference frame letterboxes only (no extra `SDL_SetWindowSize`).
- Shift+S into Dynamic resizes the window once when windowed, or only relayouts `content_window_` in fullscreen.
- Dynamic + Content aspect lock + a frame DAR change must not call `SDL_SetWindowSize`.
- Zoom, pan, and split mapping still work after a Dynamic letterbox change.
- `--conversion-fit native` with mixed 4:3 / 16:9: each side is 1:1 with black bars; split/wipe still shares one canvas.
- `--conversion-size 1920x1440 --conversion-fit native`: canvas stays 1920x1440 after seek.
- Native + a later frame larger than the canvas: conversion errors instead of downscaling.
- `M` with native padding prints a one-time warning: "Objective metrics may include conversion-canvas padding in native fit mode."
