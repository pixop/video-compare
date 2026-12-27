# Optional PixVQA metrics

Press **M** to score the current comparison pair. The default is the
existing built-in calculation. It needs no PixVQA installation and starts
no external client thread or process.

With a compatible PixVQA executable on PATH, try the following for an SDR pair.

```sh
video-compare --metrics psnr,ssim,msssim reference.mp4 encode.mp4
```

To keep the built-in output as well, choose both backends. This example
starts the worker ahead of the first **M** and measures the full overlap.

```sh
video-compare --metrics builtin,psnr,ssim,msssim \
  --metrics-options roi=full:threads=4:preload=on \
  --pixvqa "/opt/PixVQA/bin/pixvqa" reference.mp4 encode.mp4
```

For PQ, HLG or a pair containing one of each, use `--hdr` and `pu21`.
For example, the following command compares a 600-nit HLG rendering with
a native PQ encode, using all overlapping valid content. The first number
in `--hlg-peak-nits` belongs to the original left input.

```sh
video-compare --hdr --hlg-peak-nits 600: --metrics pu21 \
  --metrics-options roi=full reference-hlg.mkv encode-pq.mkv
```

## No-reference estimates

To score two versions independently with CVQA-HDR-NR, select `nr` and
press **M**. Use `--hdr` for HLG or PQ even on an SDR display.

```sh
video-compare --hdr --metrics pu21,nr --hlg-peak-nits 1000: \
  --metrics-options device=auto:preload=on \
  --pixvqa /path/to/pixvqa left-hlg.mkv right-pq.mkv
```

For a single SDR estimate on the visual right, use
`video-compare --metrics nr --metrics-options nr-sides=right:device=cpu a.mp4 b.mp4`.
`nr-sides` follows a swap. The other input can have a different transfer,
size or visible area. The player still requires a pair for comparison.

Configure the pinned CompressedVQA-HDR repository, checkpoint, calibration
profile and Python interpreter in PixVQA's `config/learned_metrics.local.toml`
or point `PIXVQA_LEARNED_CONFIG` at a trusted configuration. Use the adapter
shipped with this version of PixVQA. The model runs in a separate process
on demand. Neither the video-compare build nor the native PixVQA scores
require Python, PyTorch or a GPU. A CPU PixVQA executable can also use
a CUDA-enabled PyTorch environment.

For **M**, read `cvqa-hdr-nr[left]` and `cvqa-hdr-nr[right]` as **single-frame estimates**.
For example, the same neutral patch in two encodings can produce

```text
cvqa-device=cuda cvqa-hdr-nr[left]=7.85103637 (single-frame estimate, HLG → PQ, 1000 nits) cvqa-hdr-nr[right]=7.85103637 (single-frame estimate, PQ)
```

Each score applies the pinned model's logistic calibration to one raw
prediction. Values can exceed 10. There is no clipping, MOS mapping,
temporal pooling or QCS on **M**. These estimates are useful for inspecting
a frame. Use a sequence assessment to make claims about video quality.
The model sees the complete active picture by default, then applies its
usual short-edge resize and 384 × 384 center crop. Features outside that
crop can have little influence. A visible crop changes what the model sees.

If the setup is missing, a side is off-screen with `roi=visible`, or a
color tag is unsupported, the result gives a reason for that side.
Other eligible scores still run. With `-v`, check the effective device,
cold or warm load, upstream revision, checkpoint and profile hashes,
peak memory in bytes, crop, raw prediction and effective transfer.
Use `device=cpu` to avoid accelerator pressure. Close and reopen the
player after changing the worker's configuration or model files.

## Buffer and timed scoring

Select external metrics and use a **FIPC/3.4** worker. These three shortcuts
use the same converted comparison pictures. No additional CLI flags are
needed to enable sequence scoring. With a selection such as
`--metrics builtin,pu21,nr`, **M** includes both backends. Only PixVQA
scores the sequences and the report labels `builtin=frame-only`.

| Shortcut | What is measured |
|---|---|
| **M** | The displayed pair, including a browsed position. No QCS. |
| **Ctrl+M** | All synchronized pairs still in the buffer, oldest first, including successors of the cursor. Each pair is visited once, even during a ping-pong loop. |
| **Alt+M** | Start at the displayed pair and use buffered successors, then take newly synchronized pairs until the requested media duration is covered. |

The HUD shows model loading, capture duration, processing and the result.
Repeat the active **Ctrl+M** or **Alt+M** shortcut to cancel. A different
metrics request shows the active job and a cancellation hint.
**Shift+M** and **Ctrl+Shift+M** cycle the display mode forward and
backwards. **Escape** quits. A capture that needs more
pictures waits while paused or looping. Press **Space** to play forward.
The requested interval includes its start and excludes its end. Playback
speed, duplicate redraws and dropped screen refreshes do not change the
sample schedule. At EOF, `coverage=partial-eof` identifies a shorter
capture. Read the actual pair count and `span-us`, which includes the last
frame's duration and can reflect container timestamp rounding.

For a quick check on the default 50-frame buffer at 30 fps, allow at
least 16 pairs to accumulate, then press **Ctrl+M**.

```sh
video-compare --hdr --metrics pu21-psnr,nr \
  --metrics-options cvqa-interval=0.25:preload=on \
  --qcs-range cvqa-hdr-nr=6:9 left-hlg.mkv right-hlg.mkv
```

For a ten-second assessment at the default one-second sample interval,
press **Alt+M** during forward playback. Both HLG inputs are rendered to PQ
using their own reference levels. A PQ input stays PQ.

```sh
video-compare --hdr --metrics nr --metrics-options duration=10:device=auto \
  left-hlg.mkv right-pq.mkv
```

The snapshot retains the requested visual order, right rendition, crop,
color settings and source keys even if you seek or swap later. A live
capture cancels on seek, swap, rendition, synchronization, input alignment,
filter generation or geometry change. Zooming during a job leaves its
original crop intact. Progress and cancellation remain available when
scoring limits playback. A gap on a non-seekable stream stops a timed
capture with an incomplete-coverage warning.

A snapshot may retain at most one quarter of installed RAM up to 8 GiB
(2 GiB if RAM is unknown). For larger windows use **Alt+M** or lower
`--frame-buffer-size`. Timed capture holds up to two queued pairs plus one
in flight, with a 512 MiB limit per pair. Neither operation changes the
default 50-frame history. Each sequence is limited to 100,000 pairs.

## Saving scores

Choose a format in `--metrics-options` to export the PixVQA part of each
**M**, **Ctrl+M** or **Alt+M** request. For example, run

```sh
video-compare --hdr --metrics vmaf,cvqa-hdr-nr \
  --metrics-options roi=full:duration=10:cvqa-interval=0.25:export=both \
  reference-hlg.mkv encode-pq.mkv
```

With a full 50-frame buffer at 30 fps, **Ctrl+M** gives 50 VMAF observations
and six CVQA midpoints per eligible side. **Alt+M** covers ten seconds,
including any available successors of the displayed pair. A file ending
early yields a partial capture. Both jobs have their own files. See the
[report format and QCS example](PIXVQA_EXPORT.md) for parsing, missing
values, file naming and failure handling.

## Comparing CVQA estimated MOS with SimpleVQA

With a current PixVQA worker, **Ctrl+M** and **Alt+M** automatically
report `estimated-mos` beside each successful pooled CVQA result. Use
`nr` for both no-reference models on SDR. For example, to compare the
first two 32-frame SimpleVQA windows with CVQA on the same input frames, run

```sh
video-compare -f 64 -a on --metrics nr \
  --metrics-options roi=full:cvqa-interval=0.25:export=both \
  reference.mp4 encode.mp4
```

Press **Ctrl+M** when the first 64 pairs loop. The completion message
pairs CVQA estimated MOS with the native SimpleVQA score for each visual
side. Compare the same scene and starting frame across encodes. The
scores have similar nominal 1–5 scales, with different training data
and sampling. Their numeric gaps can vary with content and compression.
Use each model's ranking separately. Use `--metrics vmaf,nr` to include
VMAF at a supported size.

For HDR, add `--hdr`. CVQA accepts PQ and HLG rendered to PQ.
SimpleVQA requires SDR. The console records the HLG rendering conditions.
The mapping runs once on the calibrated pool, even with `qcs=off`.
The original CVQA score, midpoint scores, QCS and SimpleVQA predictions
are unchanged. **M** gives a single-frame estimate without MOS.

| Method | Source height before scaling to the comparison canvas |
| --- | --- |
| `anchor` | 1080 or 2160. Uses the existing PixVQA calibration. |
| `interpolated` | Between 1080 and 2160. Uses log-height interpolation. |
| `extrapolated` | Below 1080 or above 2160. Uses a bounded adjustment. |

These are model estimates. The two extended methods are provisional.
The height comes from each side after any input filters, independently
of the visible crop and the other input's size. Scaling and cropping
can still change the pixels scored by the model. Use `roi=full` for
repeatable comparisons. A worker without the optional `cvqa-mos`
capability reports the ordinary CVQA score and the player shows
`estimated-mos=unavailable(worker-unsupported)`. Update both PixVQA
and its Python adapter for this feature.

## How to read QCS

QCS is a percentage over the observed score distribution. Each unrounded
score contributes 0% at or below the lower bound, 100% at or above the
upper bound, and a proportional amount in between. The result is the mean
of those contributions. It cannot tell you whether drops were clustered.
Check the minimum, zero-based worst index and comparison timestamp for
the first occurrence of the lowest value.

| Metric | Default QCS bounds | Sequence score |
|---|---|---|
| PSNR, PU21-PSNR | 30 to 50 dB | Pool normalized mean squared errors, then convert to dB. A perfect pair contributes 100% to QCS. |
| SSIM, MS-SSIM and PU21 variants | 0.8 to 1 | Average the per-pair similarities. |
| VMAF | 70 to 100 | Average per-pair scores after the final motion features are available. |
| XPSNR | 30 to 50 dB | Pool distortion with PixVQA's XPSNR meter. The per-pair average feeds QCS. |
| SimpleVQA | 1 to 5 | Average the FP32 window predictions. Calculate QCS separately for each side. |
| CVQA-HDR-NR | 0 to 10 | Average raw FP32 outputs, then apply the model calibration once per visual side. Calculate QCS separately on that side's individually calibrated midpoint scores. |

The bounds apply only to QCS. No sequence score is clipped. Use
`--metrics-options qcs=off` to retain predictions and omit QCS. A regular clock and
at least two valid observations are required for QCS. Independent native
scores remain available on irregular or unknown clocks. Failed samples
are counted in `excluded`. A missing or inconsistent CVQA sample
invalidates both the pool and QCS for the affected side. Use `-v` for
individual scores, timestamps, shifts, source keys and raw model outputs.

CVQA uses complete intervals only. It follows PixVQA's file adapter by
rounding the comparison rate to the nearest integer (ties to even),
multiplying by `cvqa-interval`, then rounding half up to at least one
frame. The midpoint is at offset `floor(step/2)`. The report shows the
requested interval, frame step, effective spacing, samples per second,
complete intervals and unused tail. At 30 fps a 50-frame buffer gives
only one complete default interval, so CVQA needs a longer capture or an
explicitly shorter interval. At 0.25 seconds the step is eight frames,
giving 3.75 samples/s at indices 4, 12, 20, 28, 36 and 44 with a two-frame
tail. The player never changes the interval automatically.

## HDR and SDR VMAF

Use **Ctrl+M** on a filled buffer or **Alt+M** for ten media seconds.
Visual left is the reference. For a zoom-independent comparison, use

```sh
video-compare --hdr --metrics vmaf,pu21-psnr \
  --metrics-options roi=full:duration=10:threads=4 \
  --qcs-range vmaf=70:100 reference-hlg.mkv test-pq.mkv
```

The worker needs PixVQA's pinned CPU libvmaf with zimg and the matching
bundled JSON files. VMAF runs without Python or a GPU. It uses the actual
scoring rectangle after the fit, crop and overlap checks. A zoom that
leaves 960×540, for example, excludes VMAF and keeps eligible scores such
as PU21. The report suggests `roi=full` when the entire overlap qualifies.
The worker never scales a crop to fit a model.

| Effective input | Model family | Scoring geometry |
|---|---|---|
| Matching SDR | `vmaf_v1.0.16` | 1920×1080 at 3H or 3840×2160 at 1.5H |
| BT.2020 PQ, including HLG rendered to PQ | `hdr_vmaf_v1.1.8` | Same two exact sizes |

A comparison rate of 30 fps or less selects the standard model. Higher
rates select HFR, using the rational rate before rounding. Unknown rates,
irregular sequences, missing or mismatched assets and incompatible colors
each give a reason. No SDR fallback is used for HDR. **M** starts a fresh
one-pair context and reports a **single-frame estimate**. A sequence can
score that pair differently because motion features depend on neighbors.

For HDR, the worker renders each HLG side with its own peak and gamma.
It keeps native PQ codes, converts the resulting nonlinear RGB to limited
10-bit BT.2020 non-constant-luminance YUV 4:2:0 and sets
`limited:bt2020:pq:bt2020nc` on both libvmaf inputs. It rejects BT.2020
constant luminance. SDR uses BT.709 limited 4:2:0 at 8 bits for RGB24 or
10 bits for RGB48LE. Decoding, scaling, gain and RGB reconstruction can
change scores compared with measuring the source file directly. With
`-v`, inspect the model ID, SHA-256, rate, input colors, libvmaf build,
zimg version and every score at its original comparison timestamp.

## XPSNR and SimpleVQA

Select `--metrics xpsnr` for a fixed-rate sequence in matching signal
domains. The worker resets temporal history for each job and uses visual
left for activity weighting. RGB24 uses limited BT.709 4:2:0 at 8 bits.
For RGB48LE it keeps co-sited 4:4:4 chroma and uses 10 bits for the
backend's signed history. HLG and PQ stay in their own signal domains.
XPSNR uses first-order differences below 32 integer fps and second-order
differences from 32 fps. Mixed HLG/PQ pairs can use VMAF and PU21.

For a short SDR comparison, put the reference on the left and the encode
on the right. With a configured PixVQA worker, run

```sh
video-compare -f 64 -a on --metrics vmaf,nr \
  --metrics-options roi=full:cvqa-interval=0.25:duration=3:export=both \
  reference.mp4 encode.mp4
```

Press **Ctrl+M** once the first 64 synchronized pairs are looping. This
scores VMAF on the pair, plus CompressedVQA-HDR (CVQA-HDR-NR) and
SimpleVQA independently on each side. At 30 fps that gives 64 VMAF
measurements, eight CVQA midpoints per side and two SimpleVQA windows
per side. VMAF needs a supported crop. For SimpleVQA alone, choose
`--metrics simplevqa`. Use `nr-sides=right` to score just the encode.

To stream beyond the buffer, omit `-a on` and press **Alt+M** during
forward playback. The example captures three seconds. A capture has the
same sampling rules as a buffer. Use the same starting pair and pair
count to compare modes. Press **M** for frame metrics only.

Configure `[simplevqa]` in PixVQA's learned-metric config with the Python
interpreter, pinned SimpleVQA checkout, checkpoint and locally cached
SlowFast weights. The model uses SDR comparison pictures. Each prediction
combines one 448×448 spatial input at the window start and motion features
from 32 consecutive pictures.

| Available pairs | Default SimpleVQA result per selected side |
|---|---|
| 1–31 | Unavailable. Other eligible metrics still run. |
| 32–63 | One local estimate at index 0. QCS needs a second window. |
| 64–95 | Two predictions at 0 and 32, their mean, minimum and QCS. |
| 96 and above | One prediction per complete 32-frame window. |

The default `simplevqa-step=32` starts at the first pair of each request.
Changing the frame rate changes the time covered by a window. An
incomplete tail contributes no prediction. For example, a 50-frame
buffer uses frames 0–31 and leaves 18 frames unused. The player
reports the step and tail. For two to eight predictions, the console
also shows each start frame and score, e.g.
`predictions=[0:3.28790045,32:3.35065985]`. Use `-v` or
[export](PIXVQA_EXPORT.md) for the full series with timestamps at any
length. The same 32 inputs use the same regression batch size even when
later windows are present.

For the original file-adapter cadence use
`--metrics-options simplevqa-step=native`. It requires eight complete
rounded-fps intervals, normally about eight seconds. Motion windows
overlap below 32 fps and leave gaps above 32 fps. At the end, a short
motion window repeats the last real picture. The model still only scores
complete spatial intervals. Earlier workers without SimpleVQA in their
QCS capability list retain this original pooled-only behavior. Explicit
`simplevqa-step=32` or SimpleVQA QCS bounds require a current worker.

Use 64 frames for a quick local check. For a close decision, repeat on
another section or try `-f 128`. Keep the start frame, frame rate and
input conversion the same across encodes. On 29 scene/rate pairs at
1080p, the first 64 frames gave the lower x264 CRF a higher SimpleVQA
score in 28 cases for CRF 16 vs 35, and 20 cases for CRF 24 vs 26.
A short sample can miss a scene change or a brief defect.

The default 1–5 QCS bounds are a configurable working range without
model-specific calibration. When every prediction falls inside those
bounds, QCS is a linear rescaling of the average. Review the minimum
and start index for dips, or use a consistent target range such as
`--qcs-range simplevqa=3:4`. Each metric has its own QCS scale.

## Current scope

Use a PixVQA executable that accepts `--frame-ipc-worker`. No-reference
CVQA estimates require FIPC/3.2 or newer. Sequence jobs require at least
3.3. VMAF, XPSNR and SimpleVQA require 3.4. The client also supports 3.1
for native RGB24 and RGB48LE and 3.0 for SDR RGB24. The FIPC/2 experiments are incompatible.

| Selection | Inputs and measurement |
|---|---|
| `psnr,ssim,msssim` | Converted comparison pixels with matching transfers and primaries. SDR/SDR, PQ/PQ and HLG/HLG are supported. |
| `vmaf` | Automatic SDR or HDR model for exact 1080p or 2160p pairs at a known rate. |
| `xpsnr` | Sequence only, matching transfers and primaries. |
| `simplevqa` | SDR sequences. One prediction per complete 32-frame window by default, plus the mean and eligible QCS. |
| `nr` | CVQA-HDR-NR, plus SimpleVQA on SDR/SDR sequences. |
| `cvqa-hdr-nr` | One independent frame estimate or pooled sequence per selected visual side. SDR, native PQ and HLG rendered to PQ are supported. |
| `pu21` | All three full-resolution display-light scores for PQ and HLG, including PQ/HLG comparisons. |
| `pu21-psnr` | PU21-encoded RGB, pooled mean square error, nominal peak 256. Perfect agreement gives `inf`. A large HDR difference can give a negative dB value. |
| `pu21-ssim`, `pu21-msssim` | PU21-encoded BT.2020 photometric luminance, with the same Gaussian windows and pooling as the PixVQA file CLI. |

With `--hdr` the comparison frames remain in the original transfer even
when playback uses an SDR preview. Specify `--hdr-output sdr` to force
that preview. The response to **M** is independent of preview exposure,
HUD, magnification and subtraction. For mixed SDR/HDR material select
`--metrics builtin` for PQ-luminance comparison. **Shift+M** and
**Ctrl+Shift+M** still cycle display modes.

### How HLG is handled

HLG stays tagged HLG in the player's RGB48 comparison buffer. PixVQA
receives the peak and resolved system gamma of each original input.
The worker uses the inverse HLG OETF and one luminance-dependent gain for
all three linear RGB channels, following
[ITU-R BT.2100-3, Table 5](https://www.itu.int/dms_pubrec/itu-r/rec/bt/R-REC-BT.2100-3-202502-I%21%21PDF-E.pdf). PU21 consumes the resulting nits
directly. Input gain from `--hdr-gain` is already in the comparison pixels.
No gain is applied again. The SDR reference white is recorded separately.

For consumers that require PQ, PixVQA can encode that display light with
ST 2084. Native PQ passes through unchanged. The joined PNG export uses
the same color interpretation. A 75% HLG neutral is about 203.15 nits at
a 1,000-nit peak and 137.95 nits at 600. The nearest 16-bit HLG sample
49151 encodes as PQ 38060 and 35435 respectively. CVQA-HDR-NR receives the equivalent
full-range RGB8 values 148 and 138. Both `source=hlg` and `effective=pq`
travel with each HLG estimate.

## Options and profiles

| Argument | Behavior |
|---|---|
| `--metrics LIST` | Comma-separated names. Default `builtin`. Use `auto` for transfer-based selection or list individual metrics. Names are case-sensitive. Duplicate selections run once. |
| `--metrics-options SETTINGS` | Colon-separated `key=value` settings. |
| `--qcs-range RANGES` | Set sequence quality bounds such as `psnr=30:50,ssim=0.8:1`. No frame QCS is calculated. |
| `--pixvqa PATH` | Explicit executable file. Implies `--metrics auto` if the selection was omitted. An explicit `builtin` selection still disables PixVQA. |

The `auto` preset requests `psnr,ssim,msssim,vmaf` for two SDR frames
and `pu21-psnr,pu21-ssim,pu21-msssim,vmaf` for HDR. Selection follows
the frames after filtering. Two SDR inputs still get SDR metrics with
`--hdr` or `--10-bpc`. `auto` leaves learned models off. `all` includes
sample and no-reference requests plus XPSNR in sequence modes. Use
`cvqa-hdr-nr` to select CVQA alone, or `nr` to include SimpleVQA on SDR
sequences. Select `simplevqa` explicitly to request it on the SDR side of
a mixed pair. `--libvmaf-options` controls the built-in FFmpeg filter.

| Setting | Default | Scope |
|---|---|---|
| `device` | `auto` | Learned models prefer CUDA and can fall back to CPU in `auto`. `cpu` forces CPU, `gpu` or `cuda` require an accelerator. `mps` is unqualified. In mixed jobs native scores stay on CPU. VMAF always uses CPU. Use `auto` or `cpu` for other native-only jobs. |
| `threads` | `0` | Automatic up to four logical CPUs for RGB24 conversion and eight for RGB48LE. The temporal meters default to at most four. An explicit integer from 1 to 256 also sets the model's CPU thread budget. |
| `roi` | `auto` | `auto` and `visible` compare the visible overlap. `full` uses the complete comparison area. NR uses each full active picture except with `visible`. All exclude known native-fit padding. |
| `preload` | `off` | `on` starts the worker after the first synchronized pair and warms selected learned models on eligible inputs. |
| `duration`, `cvqa-interval` | `10`, `1` | Requested media duration for **Alt+M** and CVQA interval for both sequence modes, in positive finite seconds. |
| `simplevqa-step` | `32` | `32` for non-overlapping windows or `native` for one window per rounded second. |
| `nr-sides` | `both` | Select `both`, `left` or `right` in visual order for no-reference scoring. |
| `qcs` | `on` | Enable or disable consistency reporting for eligible sequences. |
| `export` | `off` | Save `csv`, `json` or `both` for PixVQA jobs in the current working directory. |

Preferences in `video-compare.opt` come first, followed by explicit
`-o/--options-file` profiles in order, then command-line arguments. Later
lists replace earlier lists. Later settings and ranges override by key.
Contradictory assignments in one value are errors. Bounds must be finite,
strictly increasing and for selected QCS-eligible metrics. Explicit ranges
conflict with `qcs=off`.

Only the command line or an explicitly chosen profile may supply
`--pixvqa` or enable exports. An automatic profile may specify `export=off`.
Use `--no-auto-options-file`
to ignore them. Without a path override, discovery considers only absolute
PATH entries and looks for `pixvqa` (`pixvqa.exe` on Windows). The program
is invoked directly with an argument vector. Use an explicit trusted path
when working with untrusted directories.

## Reading the result

An example after **S** swaps the second rendition to the left is

```text
PixVQA #2 reference=right-2[520000:1] test=left[520000:1] roi=320x180+0+0 ref-color=bt709 test-color=bt709 status=complete canvas=320x180 sources=320x180/320x180 pts-us=520000 left-pts-us=520000 right-pts-us=520000 shift-us=0 converted-comparison-pixels=rgb24->bt709-limited-420p8 cpu psnr=26.7545013 ssim=0.983172886 msssim=0.996655644
```

* The number identifies the request. Each bracket identifies the requested
  frame by timestamp in microseconds and filter generation. The original
  input names and one-based right rendition survive later swaps or seeks.
  PixVQA treats visual left as reference. Historical built-in SDR VMAF
  uses visual right as reference. Combined reports label both directions.
  Match immediate built-in `job=2` to `PixVQA #2` even after browsing
  elsewhere. The comparison time, both source times, filter generations,
  original dimensions and comparison canvas belong to that request.
  For NR alone, `left` and `right` identify the two inputs in visual order.
  There is no reference or paired crop.
* `roi=WIDTHxHEIGHT+X+Y` uses comparison-canvas coordinates. The player
  retains the aligned post-filter frames and sends the selected packed
  rows after range conversion and input gain. `roi=auto` uses the visible
  paired region. `roi=full` uses the entire common active picture.
  Native-fit bars and row padding are always excluded. For
  no-reference scoring the player sends each separate picture,
  cropped to its own viewport only with `roi=visible`.
* `ref-color` and `test-color` follow the visual sides. NR-only reports
  use `left-color` and `right-color` instead. Verbose output
  includes `color=primaries:matrix:source-range:source-depth:rgb-range:rgb-depth`,
  `levels=applied-gain:sdr-white:hlg-peak:gamma`, and `active` and `nr` as
  `x:y:width:height`. The ordinary SDR pipeline uses BT.709 defaults for
  missing narrow-gamut tags. Unsupported color descriptions produce an
  explicit reason. A `pu21-clamped` flag identifies the visual side with
  components or luminance outside the encoder range 0.005–10,000 nits.
* `converted-comparison-pixels` describes the sample representation. Full
  RGB24 becomes 8-bit limited-range BT.709 4:2:0, with centered 2 × 2
  chroma averaging. Full RGB48LE becomes co-sited 16-bit limited-range
  4:4:4, using BT.2020 non-constant luminance for HDR and BT.709 for SDR.
  Scores can differ from the original media before filtering or conversion.
  The built-in luminance sampling cap applies only to built-in scores.
* RGB24 needs even axes, at least 2 × 2 for PSNR and 22 × 22 for SSIM or
  MS-SSIM. RGB48LE allows odd crops, at least 1 × 1 for either PSNR and
  11 × 11 for structural scores. An ineligible metric gets a reason while
  eligible scores run. Try `roi=full` if the visible region is too small.
  Each side is limited to 8,192 per axis and 8,847,360 pixels, up to
  26,542,080 bytes for RGB24 or 53,084,160 bytes for RGB48LE.
* The client holds one job at a time and shows busy feedback for another
  request. It polls results even during pause. A missing, incompatible or
  hung worker leaves playback available. **M** retries with a fresh process
  after failure. `-v` prints selection, resolved executable, version and
  advertised capabilities.

## Development and verification

[Metrics options](../src/metrics_options.cpp) resolve user preferences.
[Playback jobs](../src/metrics_jobs.cpp) retain request context and route
reports. [The client](../src/pixvqa_client.cpp) clones reference-counted
frames, owns the worker thread and validates replies. Only that thread uses
[the SDL pipes](../src/pixvqa_process.cpp). Startup and transfer inactivity
have separate 5-second limits. Native scoring allows 15 seconds. Model
loading and inference each allow up to 105 seconds on the client. The
worker has its own shorter timeouts for the Python backend. Clean shutdown
sends `QUIT` and allows 150 ms for exit before termination and a bounded
reap. Cancellation during an incomplete exchange discards the session.

`make check` runs the options, fake-process, timeout, malformed-reply,
resource-lifetime and retry tests without PixVQA. `make integration` also
presses **M** on a paused pair against a delayed fake worker. On a host
with the integration harness and FFmpeg, use a real binary as follows.

```sh
make check-pixvqa-ipc PIXVQA_BIN=/path/to/pixvqa
make check-pixvqa-playback PIXVQA_BIN=/path/to/pixvqa
# With the pinned CPU libvmaf, zimg and bundled models
make check-pixvqa-vmaf PIXVQA_BIN=/path/to/pixvqa
make check-pixvqa-vmaf-uhd PIXVQA_BIN=/path/to/pixvqa
make bench-pixvqa-ipc PIXVQA_BIN=/path/to/pixvqa
# With the pinned CVQA model and Python environment installed
make check-pixvqa-cvqa PIXVQA_BIN=/path/to/pixvqa
make bench-pixvqa-cvqa PIXVQA_BIN=/path/to/pixvqa
# With both VMAF and CVQA available
make check-pixvqa-exports PIXVQA_BIN=/path/to/pixvqa
make check-pixvqa-exports-uhd PIXVQA_BIN=/path/to/pixvqa
# With both learned models and VMAF
make check-pixvqa-simplevqa PIXVQA_BIN=/path/to/pixvqa
```

The SimpleVQA target compares the CSV and JSON files for a 64-pair
1080p25 SDR buffer and a 2.56-second capture. It checks VMAF, CVQA,
two SimpleVQA predictions per side and custom 3–4 QCS bounds.

Use `make check-metrics-exports` for the Python 3 standard-library
round-trip and publication tests included in `make check`. The two
`check-pixvqa-exports` targets also require both HDR VMAF and the CVQA
model. They drive all three shortcuts at 1080p30 or 2160p60, parse both
formats, match the timelines and metadata, and recompute QCS, means and
minima. The checks include HLG/HLG, PQ/PQ, HLG/PQ and a deliberately
unconfigured learned model. The 1080p target also tests the 30 fps
midpoint fixture with custom bounds, swapped sides and early EOF.

For a second, independent comparison against the worker's original replies,
specify the executable verifier from the PixVQA checkout on POSIX. Each
case uses a fresh temporary directory. The verifier records control
messages only and checks both files against the same exchange.

```sh
make check-pixvqa-exports PIXVQA_BIN=/path/to/pixvqa \
  PIXVQA_EXPORT_VERIFIER=/path/to/scripts/validate_player_exports.py
```

Both VMAF targets drive **M**, **Ctrl+M** and **Alt+M** on lossless
HLG/HLG, PQ/PQ and HLG/PQ comparisons. They check the model, color
parameters, six scores and timestamps, worst index, mean and QCS against
the pinned libvmaf CLI. The two fixtures use different distortions.
Each single-frame flush gives a different estimate from the first
sequence score.

| Target | Fixture | M | First in sequence | Mean | QCS |
|---|---|---:|---:|---:|---:|
| `check-pixvqa-vmaf` | 1080p30 | 80.007124 | 98.553626 | 98.506601 | 95.022002% |
| `check-pixvqa-vmaf-uhd` | 2160p60 | 69.146486 | 88.139546 | 72.539859 | 15.993619% |

A separate Linux SDL/X11 check used an SDR preview with native HDR analysis.
For matched HLG and PQ renderings at 1080p30, a 300-pair buffer and a
ten-second live capture with a six-pair history reproduced all 300 standalone
PixVQA scores with mean 84.395099 and QCS 59.314791%.

For two 4K HEVC clips, each reference was compared with the same clip at
0.65 gain on the right. **Ctrl+M** and **Alt+M** delivered identical packed
comparison pixels and identical traces for the same 24 pairs. Both jobs
used the HDR v1.1.8 HFR 2160 model on CPU with CVQA-HDR-NR on CUDA.

| Transfer and rate | Capture length | VMAF mean | QCS (70 to 100) |
|---|---:|---:|---:|
| HLG at 50 fps | 0.48 s | 90.623665 | 68.745551% |
| PQ at 60 fps | 0.40 s | 89.345807 | 64.486024% |

Independent conversion of the recorded RGB48 pixels to limited-range
10-bit PQ 4:2:0 reproduced every score in standalone PixVQA. The largest
absolute difference from the pinned libvmaf CLI's rounded JSON was below
0.0000005. These checks cover comparison pixels before display mapping
and leave physical HDR output untested.

The playback checks also drive **Alt+M** and **Ctrl+M** with lossless
HLG and PQ fixtures. The 50-frame HLG input alternates two gray levels
only at the six scheduled midpoints and is black elsewhere. The CVQA
test checks every calibrated sample against the file adapter, including
the swapped, partial capture starting at frame 16. With bounds 7 to 8,
the HLG result is about 78.8354% QCS and the pooled score is about
7.78864. This distinguishes averaging calibrated samples from applying
the calibration to the raw mean.

The benchmark separates pipe throughput from real CPU scoring on
preallocated synthetic frames. A cold request includes process startup.
Each warm mean covers 20 requests, including IPC and scoring. The HDR
input is a pair of unequal, colored HLG and PQ ramps. These measurements
from one Linux x86-64 i7-13700K host with SDL 3.4.20 and automatic worker
thread selection exclude decode and rendering.

| Work | 1920 × 1080 warm mean | 3840 × 2160 warm mean |
|---|---:|---:|
| Pipe only, RGB24 | 2.4 ms | 11.1 ms |
| Pipe only, RGB48 | 4.9 ms | 22.0 ms |
| RGB24 and PSNR | 16.2 ms | 65.4 ms |
| RGB24 and all three sample scores | 47.7 ms | 196.4 ms |
| RGB48 and PU21-PSNR | 103.6 ms | 407.2 ms |
| RGB48 and all three PU21 scores | 142.8 ms | 533.9 ms |

The first 4K PU21 group took 570 ms. The caller spent 27 µs at p95
submitting a warm 4K job. Scoring was asynchronous at about 1.9 pairs/s.
These figures describe single-pair use on this machine.

The [color sweep](../tests/test_hlg_pq.cpp) checks 696,440 samples against
[shared Decimal anchors](../tests/fixtures/hlg_pq.tsv) and inverse PQ
half-code boundaries. It allows one 16-bit code of error and zero grayscale
reversals. The [joined PNG test](../tests/test_hdr_png.cpp) exercises
unequal reference peaks and native PQ preservation. The preview test
checks every submitted byte with a fake worker, exercises the native
FP16 upload kernel and runs against a real worker with
`make check-pixvqa-playback`. That target also decodes tagged lossless
clips and checks PU21 with 2× HLG input gain, a swap and an exposure
change. Native HDR monitor transitions still require a suitable display.

The opt-in `check-pixvqa-cvqa` test includes the real model, preview
exposure and subtraction, the native FP16 upload kernel, a swap and a
change of rendition. It also checks decoded 600-nit HLG at 2× gain
against independently calibrated RGB8 fixtures.

A separate local **M** test used lossless 4K RGB48 clips with HLG and
independently rendered PQ versions of the same frame. With
`--hdr --metrics pu21,nr` both sides gave 9.39003065 for UHD Spain at
600 nits and 10.1318349 for Haru at 4,000 nits. Exposure changes and
swaps preserved the scores. A one-sided test with a 10-bit HEVC source
matched the file adapter on the PQ rendering of the submitted pixels.
PixVQA's `scripts/validate_frame_cvqa.py` reproduces the model checks
with generated data or a supplied HLG frame.

On the host above with an RTX 5080, `bench-pixvqa-cvqa` timed 40 warm
pairs per case. The first request including model initialization took
4.5–4.7 seconds. Warm p95
covers submission through receipt of both estimates with `--metrics nr`.
Decode, presentation and paired metrics are outside this timing.

| Transfer | 1920 × 1080 p95 | 3840 × 2160 p95 |
|---|---:|---:|
| SDR | 38 ms | 72 ms |
| PQ | 42 ms | 120 ms |
| HLG | 81 ms | 217 ms |

The canonical protocol lives in PixVQA's `docs/FRAME_IPC.md`. Keep
[the protocol header](../third_party/pixvqa/fipc.hpp) and
[the picture header](../third_party/pixvqa/fipc_frame.hpp) byte-identical
to their counterparts in `include/pixvqa`. Keep the three golden exchanges
(`fipc3.golden`, `fipc31.golden` and `fipc32.golden`), `hlg_pq.tsv` and
`tests/hlg_validation.hpp` synchronized. The generator is
`tests/hlg_reference.py` in PixVQA.
