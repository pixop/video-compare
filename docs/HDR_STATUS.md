# HDR playback and analysis (SDL 3.4.20)

See the [playback review and benchmarks](benchmark_hdr_playback.md) for correctness findings, 4K timings, the direct upload path and remaining hardware checks.

## What works (software-verified)

- SDR remains the default. Use `--hdr` to mix [SDR inputs](#hdr-inputs), HDR10 (PQ) and HLG. Each SDR input has a configurable reference white (default 100 nits).
- Native PQ and HLG inputs require BT.2020 primaries and a supported matrix (`bt2020nc` for YUV). BT.2020 CL is rejected. SDR and JPEG inputs are qualified separately.
- With `hdr_force_full_range_rgb_output`, `FormatConverter` converts limited-range YUV and explicitly limited RGB to **full-range RGB48** and preserves transfer metadata (`tests/test_hdr_yuv_fixture`).
- Native output converts each input to absolute linear nits, transforms BT.2020 to BT.709 and scales for `SDL_PIXELFORMAT_RGBA64_FLOAT` upload. Nominal scRGB content white is 80 nits on Windows and 100 nits on macOS. Video and magnification compensate for SDL's SDR white multiplier. The HUD follows the system SDR brightness setting. Overlay text gets an additional linear luminance multiplier (`--hdr-text-boost`, default 2). Use 1 for the original brightness.
- HLG uses a [configurable reference display](#hlg-reference-display). At the default 1,000-nit peak, 75% neutral gray measures about 203 nits and 75% red measures about 40.85 nits.
- With `--hdr`, the console reports either native HDR or HDR analysis with a tone-mapped SDR display. Use `-v` for the renderer, texture format, reference levels and HDR headroom or preview exposure.
- **Shift+X** reports the current output mode, native HDR headroom or SDR preview exposure, input gains, SDR reference white, HLG reference peak and system gamma. Gains and reference levels follow the original left input and the selected right input even when you swap their positions.
- **P** prints full-range 16-bit RGB and YUV (Y′, Cb, Cr) after conversion and any `--hdr-gain`. YUV uses each input’s matrix, with neutral chroma at 32768. For RGB sources the readout uses BT.2020 coefficients for BT.2020 primaries, BT.601 for SD primaries and BT.709 for BT.709 or Display P3. The nits value is linear BT.2020 content luminance before the OS and display process it. When both sides contain picture data, `ΔY` is left minus right in nits.
- By default **M** reports PSNR and SSIM for `[PQ luminance]` and includes the compared coordinates for a crop. It computes BT.2020 luminance in nits, encodes it with PQ and compares the resulting values with a peak of 1. Sampling runs on demand on a grid capped at 1920×1080.
- Use [PixVQA](PIXVQA.md#compare-hlg-and-pq) for HDR VMAF and no-reference CVQA-HDR-NR scores on HLG and PQ video.
- **F** saves both input frames with any `--hdr-gain` adjustment as tagged 16-bit PNGs. The `_osd_` PNG includes visible overlays and captures the app’s output before OS or monitor processing. It uses BT.2020 PQ for native HDR and sRGB for the SDR preview. Export requires an FFmpeg PNG encoder that writes color tags. HDR framebuffer readback still needs macOS and Windows testing.
- **Shift+F** saves both tagged input cutouts and a joined PNG. When color tags or the applicable reference levels differ, the joined image uses full-range BT.2020 PQ with each side at its own playback level. PQ values already include input gain and are copied directly.
- **F1** (histogram), **F2** (vectorscope) and **F3** (waveform) share one asynchronous worker that starts on demand. Only open scopes contribute to the job. Resizing reuses the latest counts or waveform preview. Closing one scope while paused keeps the other previews until the worker refreshes them.
- **F2** by default projects native PQ/HLG directly from full-range nonlinear RGB48 to signed BT.2100 Table 6 Cb/Cr on a fixed **257×257** grid (−0.5…+0.5). The BT.2111-2 (2020) main chromatic bar targets use 10-bit HLG 75% narrow-range R′G′B′ (721 on, 64 off; normalize by subtracting 64 and dividing by 876) or PQ 58% full-range R′G′B′ (593 on, 0 off; divide by 1023). The vectorscope converts each SDR input to linear BT.2020 at the configured reference white, then encodes it to BT.2020 PQ RGB48 for the common projection (labeled derived and referenced to the PQ bars). Unsupported metadata makes only that pane unavailable. Equal signal coordinates do not imply appearance matching across PQ/HLG. See `tests/test_hdr_vectorscope` and `tests/test_hdr_yuv_fixture`.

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

### Default playback without `--hdr`

Automatic tone mapping starts at 500 nits for HDR inputs. Set the initial peak with
`-L` for the left input or `-R` for the right. MaxCLL metadata can update this value.
Use `-T rel` for an approximate comparison of relative brightness.

    video-compare -R 850 sdr_video.mp4 hdr_video.mp4
    video-compare -T rel -L 500 hdr_video.mp4 sdr_video.mp4

### HDR output selection

| Option with `--hdr` | Behavior |
|---|---|
| `--hdr-output auto` (default) | Use native HDR on an active HDR display with Metal or Direct3D 11. Otherwise show the SDR preview, including on Linux. |
| `--hdr-output native` | Fail at startup if native HDR is unavailable. Warn if HDR becomes inactive during playback. |
| `--hdr-output sdr` | Always show the SDR preview, even on an HDR display. |

With an HDR-capable linear renderer, automatic mode switches between native HDR and the
preview when the window moves between HDR and SDR displays. A renderer that only supports
sRGB stays in preview mode.

### SDR preview with HDR analysis

Use `--hdr-exposure` to set the initial exposure in stops (−16 to +16, default 0).
You can adjust exposure during playback or while paused.

- `B` decreases exposure by 0.5 EV.
- `N` increases exposure by 0.5 EV.

The same exposure applies to both inputs and the magnifier. Native playback, scopes,
pixel readouts, metrics, subtraction values and source PNGs are independent of exposure.

    video-compare --hdr --hdr-output sdr --hdr-exposure -2 reference.mkv encode.mkv

The preview uses a fixed Reinhard curve. For BT.2020 luminance `Y` in nits, the output
in linear display light is `Y / (Y + 100 × 2^−EV)`. At 0 EV, 100 nits maps to half
brightness. The same scale applies to all three channels. Colors outside the BT.709
gamut move toward the gray of equal luminance until they fit. An sRGB lookup table
encodes the result for a 10-bit texture when supported or an 8-bit texture otherwise.
When automatic mode keeps a linear Metal or Direct3D 11 renderer on an SDR screen,
it uses an 8-bit sRGB texture so the sampler decodes it correctly.
Diagnostic subtraction colors bypass tone mapping. Text uses `--hdr-text-boost` with
the same curve at a fixed 0 EV so adjusting picture exposure keeps the HUD readable.

### HDR inputs

`--hdr` enables 10-bit processing and disables FFmpeg tone mapping. Use
`--sdr-white-nits` to set the SDR content reference white (default 100 nits).

The transfer curve determines how code values map to light. The primaries determine
the gamut. `--hdr` uses both tags, including when you select `--hdr-output sdr`.

| FFmpeg transfer (`--color-trc`) | How the player interprets it |
|---|---|
| `bt709`, `smpte170m`, `bt2020-10`, `bt2020-12` | SDR video, ideal-black BT.1886 (gamma 2.4) |
| `iec61966-2-1` | sRGB curve, including Display P3 |
| `bt470m` (`gamma22`), `bt470bg` (`gamma28`) | Gamma 2.2 and gamma 2.8, respectively |
| `linear` | Display-linear light from black to SDR reference white. At 100 nits, 0.5 represents 50 nits. |
| `smpte2084`, `arib-std-b67` | PQ and HLG, respectively, with BT.2020 primaries |

BT.2020 SDR can carry a `bt709` transfer tag. The player keeps the BT.2020
primaries and uses the `bt2020nc` matrix for YCbCr. A `bt2020-10` or
`bt2020-12` transfer defaults to BT.2020 primaries when they are missing.
For video with wide-gamut primaries and no transfer, supply the known curve.
For example, if the right input is known to be 10-bit BT.2020 SDR, use

    video-compare --hdr --color-trc :bt2020-10 hdr10.mkv wide-sdr.mp4

Display P3 uses P3-D65 primaries (`smpte432`) and the sRGB curve. The player
also accepts linear P3-D65. It preserves signed components when converting to
scRGB. RGB scope plots show components below zero at the bottom of the scale.
DCI-P3 (`smpte431`) uses a different white point and remains unsupported.

Untagged YUV video defaults to limited-range BT.709 with a warning. A BT.601 matrix
alone cannot distinguish BT.470BG (625-line PAL) from SMPTE 170M (525-line NTSC).
Supply the source primaries when they are missing.

Untagged JPEG stills default to sRGB and full-range JPEG YCbCr. The player
ignores embedded JPEG ICC profiles with a warning. For a known Display P3
JPEG on the left, specify the primaries explicitly.

    video-compare --hdr --left-demuxer image2:loop=1 --color-primaries smpte432: still.jpg hdr10.mkv

### Per-video reference levels

With `--hdr`, `--sdr-white-nits` sets SDR reference white (default 100 nits) and
`--hlg-peak-nits` sets the HLG reference display peak (default 1,000 nits). Each accepts
whole numbers from 1 to 10,000. PQ already encodes absolute luminance. Both settings
leave PQ inputs, the physical display and the available HDR headroom unchanged.

| Example | Left | All right inputs |
|---|---|---|
| `--sdr-white-nits 203` | 203 nits | 203 nits |
| `--sdr-white-nits :203` | 100 nits | 203 nits |
| `--hlg-peak-nits 600:` | 600 nits | 1,000 nits |
| `--hlg-peak-nits 600:400` | 600 nits | 400 nits |

Append `::sdr-white-nits=80` or `::hlg-peak-nits=400` to a right filename to override
just that input. Use a single value after `=`. Switching inputs with `Tab` or swapping
sides with `S` keeps each video's settings with it.

    video-compare --hdr --sdr-white-nits :203 reference.mkv a.mkv b.mkv::sdr-white-nits=80

Verbose output (`-v`) lists differing values in command-line order, separated by
colons. `Shift+X` reports the original left input and the selected right input in
that order. Equal values appear once.

### HLG reference display

To see how a change in peak affects the same HLG signal, open the video twice.

    video-compare --hdr --hlg-peak-nits 600:1000 hlg.mkv __

At 600 nits, system gamma falls from 1.2 to about 1.107. A 75% neutral HLG signal
then measures about 138 nits instead of 203. Use `-v` or `Shift+X` to see both settings.

The selected peak affects playback, subtraction, luminance and RGB scopes, pixel
luminance, metrics, screenshots and cutouts converted to PQ. With input gain at 1,
changing the peak preserves HLG signal values in the vectorscope, YUV scopes, RGB
and YUV pixel readouts and individual HLG PNGs.

Following [ITU-R BT.2100-3, Table 5, Note 5f](https://www.itu.int/dms_pubrec/itu-r/rec/bt/R-REC-BT.2100-3-202502-I%21%21PDF-E.pdf#page=9),
the system gamma is `1.2 + 0.42 × log10(peak / 1000)` from 400 through 2,000 nits.
Outside that range it is `1.2 × 1.111^log2(peak / 1000)`. After the inverse HLG OETF,
all three scene-linear channels share the gain `peak × Y_scene^(gamma − 1)`, where
`Y_scene = 0.2627R + 0.6780G + 0.0593B`. Black maps to zero.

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
for that transfer, corresponding to 10,000 nits for PQ white, the selected HLG peak
for HLG white and the configured reference white for SDR. Use `--sdr-white-nits` to raise SDR white
while preserving highlight detail.

Gain 1 skips processing. For other values the converter builds a lookup table from the
same transfer curves used for playback. HLG uses a scene-linear factor of
`gain^(1/gamma)` so its display-linear light level scales by the requested amount
at the selected reference peak.

### HDR subtraction

Press `0` to show linear-light differences on the right, then use `Y` to cycle
through the mappings. Fixed gain maps a 100-nit difference to white. Adaptive
linear, square root and signed modes scale differences using the sampled 99th
percentile across the whole frame. Signed mode shows equal pixels as neutral gray.
Press `U` to toggle luminance-only comparison.

## Architecture boundaries

- `hdr_native` qualifies the inputs and CLI options once at startup. `hdr_metadata` owns color-tag parsing, defaults and validation. SDL output probing lives separately in `hdr_output`.
- The existing decoder, filter graph, canvas geometry and input handling are shared. Both `--hdr` output paths use the same full-range RGB48 frames for analysis. Only the final upload differs. `hdr_native_fp16_upload.cpp` produces scRGB and `hdr_preview.cpp` produces packed sRGB. Both reuse the same linear-light subtraction mapping.
- `video_compare_native_hdr.cpp` schedules HDR histogram, waveform and vectorscope jobs asynchronously. Geometry comes from the frames on screen, so switching renditions or swapping inputs cannot leave a job with the wrong content bounds. Workers produce data only. SDL drawing and presentation remain on the main thread.

## SDL 3.4.20 backend audit (source-only)

Set `SDL34_SOURCE` to an SDL 3.4.20 source checkout when running `make check` to audit the D3D11 and Metal shader sources for PQ decode and `mat2020to709`, and the renderer sources for floating-point texture support. The audit skips when no source checkout is specified.

**Hardware coverage:** Initial macOS Metal comparisons were tested on a MacBook Pro. The architecture refactor still needs a native HDR retest. Linux CI does not validate either Metal or Windows D3D11 HDR output.

## Remaining blockers

| Item | Notes |
|------|--------|
| Linux native output | HDR analysis and SDR preview work on Linux. Native HDR presentation requires Metal or Direct3D 11. |
| HDR vectorscope (F2) | Native BT.2020 Cb/Cr and B′/R′ signal plots implemented (`tests/test_hdr_vectorscope`, `tests/test_hdr_scope_channels`). Visual E2E on real HDR panels still required. |
| Visual E2E on real HDR panels | Requires Win/mac hardware. |
