# WIP: Native HDR status (SDL 3.4.20)

See the [playback review and benchmarks](benchmark_hdr_playback.md) for correctness findings, 4K timings, the direct upload path and remaining hardware checks.

## What works (software-verified)

- SDR remains the default. Opt into `--hdr` to mix BT.601/BT.709 SDR, PQ HDR10 and HLG. The 625-line and 525-line SD gamuts are distinct. SDR uses ideal-black BT.1886 with configurable reference white (default 100 nits).
- Native PQ and HLG inputs require BT.2020 primaries and a supported matrix (`bt2020nc` for YUV). BT.2020 CL is rejected. SDR and JPEG inputs are qualified separately.
- With `hdr_force_full_range_rgb_output`, `FormatConverter` converts limited-range YUV and explicitly limited RGB to **full-range RGB48** and preserves transfer metadata (`tests/test_hdr_yuv_fixture`).
- Each input is converted to absolute linear nits, transformed from BT.2020 to BT.709 and scaled for `SDL_PIXELFORMAT_RGBA64_FLOAT` upload. Nominal scRGB content white is 80 nits on Windows and 100 nits on macOS. Video and magnification compensate for SDL's SDR white multiplier. The HUD follows the system SDR brightness setting. Overlay text gets an additional linear luminance multiplier (`--hdr-text-boost`, default 2). Use 1 for the original brightness.
- BT.2100 HLG per Table 5: inverse OETF per channel (65536-entry LUT), **one** OOTF gain `1000·Y_scene^0.2` on RGB with `Y_scene=0.2627R+0.678G+0.059B` scene-linear (`hdr_rgb48_pixel_to_display_linear_nits` shared by picker, renderer, metrics). Neutral 0.75 → ~203 nits; saturated (0.75,0,0) → **~40.85** Y nits (not ~53 from per-channel gamma).
- Native `--hdr` requires a D3D11 or Metal renderer and active HDR on the renderer, window and display (`hdr_output::require_viable_native_hdr_output`). Linux fails this startup check.
- **P** prints full-range 16-bit RGB and YUV (Y′, Cb, Cr) after conversion and any `--hdr-gain`. YUV uses each input’s matrix (BT.601 or BT.709 for SDR, BT.2020 for PQ and HLG), with neutral chroma at 32768. The nits value is linear BT.2020 content luminance before the OS and display process it. When both sides contain picture data, `ΔY` is left minus right in nits.
- **M** reports PSNR and SSIM for `[PQ luminance]` and includes the compared coordinates for a crop. It computes BT.2020 luminance in nits, encodes it with PQ and compares the resulting values with a peak of 1. Sampling runs on demand on a grid capped at 1920×1080. HDR VMAF is unavailable.
- **F** saves both input frames with any `--hdr-gain` adjustment as tagged 16-bit PNGs. The BT.2020 PQ `_osd_` PNG includes visible overlays and captures the app’s output before OS or monitor tone mapping. Export requires an FFmpeg PNG encoder that writes color tags. HDR framebuffer readback still needs macOS and Windows testing.
- **Shift+F** saves both tagged input cutouts and a joined PNG. For mixed color inputs, the joined image uses full-range BT.2020 PQ at playback reference levels. PQ values already include input gain and are copied directly.
- **F1** (histogram), **F2** (vectorscope) and **F3** (waveform) share one asynchronous worker that starts on demand. Only open scopes contribute to the job. Resizing reuses the latest counts or waveform preview. Closing one scope while paused keeps the other previews until the worker refreshes them.
- **F2** by default projects native PQ/HLG directly from full-range nonlinear RGB48 to signed BT.2100 Table 6 Cb/Cr on a fixed **257×257** grid (−0.5…+0.5). The BT.2111-2 (2020) main chromatic bar targets use 10-bit HLG 75% narrow-range R′G′B′ (721 on, 64 off; normalize by subtracting 64 and dividing by 876) or PQ 58% full-range R′G′B′ (593 on, 0 off; divide by 1023). Tagged BT.709, sRGB and both BT.601 gamuts use their SDR transfer and gamut to reach linear BT.2020 at the configured reference white, then are encoded to BT.2020 PQ RGB48 for the common projection (labeled derived and referenced to the PQ bars). Unsupported metadata makes only that pane unavailable. Equal signal coordinates do not imply appearance matching across PQ/HLG. See `tests/test_hdr_vectorscope` and `tests/test_hdr_yuv_fixture`.

## HDR scopes

Use `F1`, `F2` or `F3` to toggle a scope, or open it at startup with the corresponding
`--histogram-window`, `--vectorscope-window` or `--waveform-window` flag. Both panes use the
same scale. The vectorscope opens at 800×432 and the other scopes at 1024×256. An explicit
`--scope-size` applies to all three.

When zoom or pan limits the visible region, each scope title shows its top-left and
bottom-right pixels in the same coordinates as SDR, for example
`Waveform (HDR)   (100,50)-(599,349)`. Both endpoints are inclusive. At full frame
the title is simply `Waveform (HDR)`.

Choose a single `--scope-color-mode` or specify `histogram:vectorscope:waveform`.
Empty or omitted fields keep the HDR defaults (`luminance:yuv:luminance`). For example,
to compare red-channel histograms, chroma vectorscopes and RGB parades, use

    video-compare --hdr --scope-color-mode rgb:yuv:rgb --histogram-options components=r \
        --histogram-window --vectorscope-window --waveform-window reference.mkv encode.mkv

| Mode | Histogram and waveform | Vectorscope |
|---|---|---|
| `luminance` | BT.2020 photometric luminance in nits | Cb/Cr |
| `rgb` | Linear BT.2020 R, G and B in nits | B′ horizontally and R′ vertically |
| `yuv` | Nonlinear Y′ (0 to 1), Cb and Cr (−0.5 to +0.5) | Cb/Cr |

Luminance and RGB use PQ-spaced axes. Y′CbCr and the
vectorscope use the PQ or HLG signal after conversion to full-range RGB48 and any
`--hdr-gain` adjustment. For SDR inputs these signal views use derived BT.2020 PQ.
Matching signal values across PQ and HLG can represent different brightness levels.

With `--hdr`, each options flag takes a colon-separated list of native `key=value` settings.
The settings also apply when you open the scope later. For example, to inspect near-neutral
chroma and compare highlights up to 1,000 nits, run

    video-compare --hdr --vectorscope-window --vectorscope-options zoom=4:intensity=0.8 \
        --waveform-window --waveform-options max_nits=1000 reference.mkv encode.mkv

| Flag | Setting | Accepted values | Default |
|---|---|---|---|
| `--histogram-options` | `display_mode` or `d` | `overlay` (0), `parade` (1), `stack` (2) | `stack` |
| `--waveform-options` | `display` or `d` | `overlay` (0), `stack` (1), `parade` (2) | `parade` |
| `--histogram-options` | `levels_mode` | `linear`, `logarithmic` | `linear` |
| `--histogram-options` and `--waveform-options` | `max_nits` | Integer from 100 to 10000 in `luminance` or `rgb` mode | `10000` |
| `--histogram-options` and `--waveform-options` | `components` | One of `r`, `g`, `b` in `rgb` mode or `y`, `cb`, `cr` in `yuv` mode | All channels of the chosen mode |
| `--histogram-options` and `--waveform-options` | `graticule` | `white`, `none` | `white` |
| `--vectorscope-options` | `graticule` | `color`, `white`, `none` | `color` |
| `--vectorscope-options` | `targets` | `1` or `0` for reference boxes | `1` |
| `--vectorscope-options` | `labels` | `1` or `0` for axis and target names | `1` |
| `--vectorscope-options` | `zoom` | `1`, `2`, `4` | `1` |
| `--vectorscope-options` and `--waveform-options` | `intensity` | Trace brightness from 0 to 1 | `1` |

Each pane can show RGB or YUV channels in separate rows (`stack`), side by side
(`parade`) or together (`overlay`). A stacked waveform keeps the full width for
each channel. Luminance and isolated components always use the whole plot.

Overlapping RGB traces mix to yellow (R+G), magenta (R+B), cyan (G+B) or white
(all three). In YUV overlays, neutral chroma lines up with Y′ at 0.5. Read Y′
on the upper histogram scale or left waveform scale and chroma on the lower
or right scale.

- **F1** shows the percentage of pixels in each of 256 bins per channel. Use
  `--histogram-options levels_mode=logarithmic` to reveal small populations. Only the
  percentage axis changes. The logarithmic scale uses a soft floor of 0.0001% to include zero.
  Pixels above `max_nits` still count toward the total. The orange readout shows their share
  or, below 0.01%, their count. In a three-channel histogram it names the affected channels.
- **F2** shows signal density in cyan. The colored boxes mark the BT.2111-2
  reference bars for each pane. In RGB mode, the diagonal marks equal B′ and R′.
  Red and yellow share a target, as do blue and cyan. Zoom magnifies the center of the grid.
  Targets outside the view disappear and an orange warning indicates off-scale samples.
  `graticule=none` hides the grid, reference boxes and labels together.
- **F3** plots samples by horizontal position. A gold line marks the peak luminance in
  each column. RGB and YUV use a brighter shade of each trace for its peak.
  The trace samples up to 540 rows per pane, while the peak scan includes every row.
  Orange marks columns that exceed `max_nits`, even when `intensity=0`.

F1 and F3 have independent `max_nits` limits. Changing a limit affects the view only.

In SDR mode the three options flags accept FFmpeg filter options. Explicit `components` or
`c` settings take precedence. The default SDR waveform shows Y′ alone. Explicitly selecting
`yuv` shows all three components. HDR mode rejects unknown keys, duplicate keys, invalid
values and incompatible options at startup. If your `video-compare.opt` contains SDR-specific
settings, use `--no-auto-options-file` to skip it.

## Playback details

### SDR display

Automatic tone mapping starts at 500 nits for HDR inputs. Set the initial peak with
`-L` for the left input or `-R` for the right. MaxCLL metadata can update this value.
Use `-T rel` for an approximate comparison of relative brightness.

    video-compare -R 850 sdr_video.mp4 hdr_video.mp4
    video-compare -T rel -L 500 hdr_video.mp4 sdr_video.mp4

### Native HDR inputs

`--hdr` enables 10-bit processing and disables FFmpeg tone mapping. HLG uses a
1,000-nit reference peak. `--sdr-white-nits` sets the SDR content reference and
leaves display settings unchanged.

Untagged YUV video defaults to limited-range BT.709 with a warning. A BT.601 matrix
alone cannot distinguish BT.470BG (625-line PAL) from SMPTE 170M (525-line NTSC).
Supply the source primaries when they are missing, and specify ambiguous wide-gamut
color tags explicitly.

Untagged JPEG stills default to sRGB and full-range JPEG YCbCr. Embedded JPEG ICC
profiles are ignored with a warning, so non-sRGB colors may differ. This example
loops a still image alongside an HDR video.

    video-compare --hdr --left-demuxer image2:loop=1 still.jpg hdr10.mkv

### Input gain

With `--hdr`, use `--hdr-gain` to multiply the light level of each input after filtering
and range conversion. A 100-nit patch becomes 203 nits at a gain of 2.03. The adjusted
frames feed playback, magnification, subtraction, scopes, pixel readouts, metrics and
every PNG export. Overlay brightness is controlled separately by `--hdr-text-boost`.

| Option | Effect |
|---|---|
| `--hdr-gain 2` | Double brightness on all inputs |
| `--hdr-gain 2.03:1` | Boost the left input by 2.03× and keep the right inputs unchanged |
| `--hdr-gain 0.5:` | Halve brightness on the left |
| `--hdr-gain :0.5` | Halve brightness on all right inputs |

Factors must be positive. An omitted side defaults to 1. To override one right input,
append `::hdr-gain=0.75` to its filename. Gain stays with the input when you swap sides.

The original transfer and primaries are preserved. Channels clip at the maximum code
for that transfer, corresponding to 10,000 nits for PQ white, 1,000 nits for HLG white
and the configured reference white for SDR. Use `--sdr-white-nits` to raise SDR white
while preserving highlight detail.

Gain 1 skips processing. For other values the converter builds a lookup table from the
same transfer curves used for playback. HLG uses a scene-linear factor of
`gain^(1/1.2)` so its display-linear light level scales by the requested amount.

### Native HDR subtraction

Press `0` to show linear-light differences on the right, then use `Y` to cycle
through the mappings. Fixed gain maps a 100-nit difference to white. Adaptive
linear, square root and signed modes scale differences using the sampled 99th
percentile across the whole frame. Signed mode shows equal pixels as neutral gray.
Press `U` to toggle luminance-only comparison.

## Architecture boundaries

- `hdr_native` qualifies the inputs and CLI options once at startup. `hdr_metadata` owns color-tag parsing, defaults and validation. SDL output probing lives separately in `hdr_output`.
- The existing decoder, filter graph, canvas geometry and input handling are shared. Only native HDR enables the full-range RGB48 conversion contract. From there the SDR upload and metrics keep their own paths, while `display_native_hdr.cpp` owns HDR upload, subtraction, inspection and screenshot capture. The same color math serves playback and analysis.
- `video_compare_native_hdr.cpp` schedules native HDR waveform/histogram jobs without routing them through the synchronous SDR scope path. Geometry comes from the frames on screen, so switching renditions or swapping inputs cannot leave a job with the wrong content bounds. Workers produce data only; SDL application and presentation remain on the main thread.

## SDL 3.4.20 backend audit (source-only)

Set `SDL34_SOURCE` to an SDL 3.4.20 source checkout when running `make check` to audit the D3D11 and Metal shader sources for PQ decode and `mat2020to709`, and the renderer sources for floating-point texture support. The audit skips when no source checkout is specified.

**Hardware coverage:** Initial macOS Metal comparisons were tested on a MacBook Pro. The architecture refactor still needs a native HDR retest. Linux CI does not validate either Metal or Windows D3D11 HDR output.

## Remaining blockers

| Item | Notes |
|------|--------|
| Linux interactive `--hdr` | Expected startup failure (no D3D11/Metal + HDR display). |
| Per-input mixed reference peaks (HLG) | Single `kHlgReferencePeakNits` (1000) for OOTF; no per-file override yet. |
| HDR VMAF | Not implemented (libvmaf lacks HDR color metadata). PQ luminance PSNR/SSIM only. |
| HDR vectorscope (F2) | Native BT.2020 Cb/Cr and B′/R′ signal plots implemented (`tests/test_hdr_vectorscope`, `tests/test_hdr_scope_channels`). Visual E2E on real HDR panels still required. |
| Visual E2E on real HDR panels | Requires Win/mac hardware. |
