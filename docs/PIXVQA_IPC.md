# PixVQA reference

See [Using PixVQA with video-compare](PIXVQA.md) for setup and examples.
For individual settings, see [Options and profiles](#options-and-profiles).
The [metric table](#current-scope) lists input requirements.

## Combining metrics

Include `builtin` in the list to print built-in frame scores alongside
PixVQA scores. This example starts PixVQA before the first **M** and
measures the full overlap.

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
a [CUDA or MPS PyTorch environment](#device-selection).

Press **M** for a single-frame estimate on each side. The same neutral
patch in HLG on the left and PQ on the right can give

```text
PixVQA: [00:00:00.000|00:00:00.000]
  Left   CVQA-HDR-NR(7.85) (estimate) [HLG → PQ, 1000 nits]
  Right  CVQA-HDR-NR(7.85) (estimate)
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

Select external metrics and use a **FIPC/3.5** worker. These three shortcuts
use the same converted comparison pictures. No additional CLI flags are
needed to enable sequence scoring. With a selection such as
`--metrics builtin,pu21,nr`, **M** includes both backends. Only PixVQA
scores the sequences.

| Shortcut | What is measured |
|---|---|
| **M** | The displayed pair, including a browsed position. No QCS. |
| **Ctrl+M** | All synchronized pairs still in the buffer, oldest first, including successors of the cursor. Each pair is visited once, even during a ping-pong loop. |
| **Alt+M** | Start at the displayed pair and use buffered successors, then take newly synchronized pairs until the requested media duration is covered. |

The player shows progress and the result on screen. Repeat **Ctrl+M**
or **Alt+M** to cancel the current measurement. The player discards the
results and keeps loaded models ready for the next job when the worker
responds in time.

**Shift+M** and **Ctrl+Shift+M** cycle the display mode forward and
backwards. **Escape** quits. A capture that needs more
pictures waits while paused or looping. Press **Space** to play forward.
The requested interval includes its start and excludes its end. Playback
speed, duplicate redraws and dropped screen refreshes do not change the
sample schedule. If the video ends early, the console shows the frame
count and actual duration, including the last frame. Use `-v` to see
`coverage=partial-eof` and the duration in microseconds (`span-us`).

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
capture and displays the reason.

A snapshot may retain at most one quarter of installed RAM up to 8 GiB
(2 GiB if RAM is unknown). For larger windows use **Alt+M** or lower
`--frame-buffer-size`. Timed capture holds up to two queued pairs plus one
in flight, with a 512 MiB limit per pair. Neither operation changes the
default 50-frame history. Each sequence is limited to 100,000 pairs.

## Saving scores

Use `--metrics-options export=csv`, `export=json` or `export=both` to save
the PixVQA scores for each measurement. See [PixVQA report files](PIXVQA_EXPORT.md)
for file naming, missing values and error handling. In the example there,
a full 50-frame buffer at 30 fps gives 50 VMAF scores and six CVQA samples
per eligible side.

## Comparing CVQA estimated MOS with SimpleVQA

With a current PixVQA worker, **Ctrl+M** and **Alt+M** automatically
show the estimated mean opinion score (MOS) beside each pooled CVQA result. Use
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

PixVQA marks interpolated and extrapolated estimates as provisional, e.g.
`est. MOS(3.78) [720p, provisional]`. Use `-v` or a [report](PIXVQA_EXPORT.md)
for the method and source height.

The height comes from each side after any input filters, independently
of the visible crop and the other input's size. Scaling and cropping
can still change the pixels scored by the model. Use `roi=full` for
repeatable comparisons. Use the Python adapter shipped with PixVQA
for the estimated MOS.

## How to read QCS

QCS is a percentage over the observed score distribution. Each unrounded
score contributes 0% at or below the lower bound, 100% at or above the
upper bound, and a proportional amount in between. The result is the mean
of those contributions. It cannot tell you whether drops were clustered.
Use `-v` for the minimum, zero-based frame index and comparison timestamp
of the first occurrence of the lowest value.

| Metric | Default QCS bounds | Sequence score |
|---|---|---|
| PSNR, PU21-PSNR | 30 to 50 dB | Pool normalized mean squared errors, then convert to dB. A perfect pair contributes 100% to QCS. |
| SSIM, MS-SSIM and PU21 variants | 0.8 to 1 | Average the per-pair similarities. |
| ColorVideoVDP | 0 to 10 JOD | QCS uses the JOD-equivalent trace. The video score uses the model's own temporal pooling. |
| VMAF | 70 to 100 | Average per-pair scores after the final motion features are available. |
| XPSNR | 30 to 50 dB | Pool distortion with PixVQA's XPSNR meter. The per-pair average feeds QCS. |
| SimpleVQA | 1 to 5 | Average the FP32 window predictions. Calculate QCS separately for each side. |
| CVQA-HDR-NR | 0 to 10 | Average raw FP32 outputs, then apply the model calibration once per visual side. Calculate QCS separately on that side's individually calibrated midpoint scores. |

The bounds apply only to QCS. No sequence score is clipped. Use
`--metrics-options qcs=off` to retain predictions and omit QCS. A regular clock and
at least two valid observations are required for QCS. Independent native
scores remain available on irregular or unknown clocks. Failed samples
appear as skipped in the console and as `excluded` with `-v`. A missing or inconsistent CVQA sample
invalidates both the pool and QCS for the affected side. Use `-v` for
individual scores, timestamps, shifts, source keys and raw model outputs.

CVQA uses complete intervals only. It follows PixVQA's file adapter by
rounding the comparison rate to the nearest integer (ties to even),
multiplying by `cvqa-interval`, then rounding half up to at least one
frame. The midpoint is at offset `floor(step/2)`. Verbose output shows the
requested interval, frame step, effective spacing, samples per second,
complete intervals and unused tail. At 30 fps a 50-frame buffer gives
only one complete default interval, so CVQA needs a longer capture or an
explicitly shorter interval. At 0.25 seconds the step is eight frames,
giving 3.75 samples/s at indices 4, 12, 20, 28, 36 and 44 with a two-frame
tail. The player never changes the interval automatically.

## CAMBI

Use `--metrics cambi` to measure banding, or `--metrics vmaf,cambi` to
include VMAF. CAMBI runs on CPU and requires a PixVQA build with pinned
libvmaf. It needs no weights or known frame rate. Each side needs at
least 216 × 216 active pixels. Use `roi=visible` to check a crop.

CAMBI scores limited-range luma reconstructed from the comparison
pixels. BT.709 SDR uses BT.1886 at 8 or 10 bits. HDR uses 10-bit PQ,
with [HLG rendered per input](#how-hlg-is-handled). Scaling, filtering
or rounding during RGB conversion can change the score relative to
running PixVQA on the original YUV file.

Lower values indicate less banding. A sequence gives one score per
frame and the arithmetic mean per side. Use `-v` for the maximum and
the first frame where it occurs. CAMBI has no QCS or HDR severity grade.

## ColorVideoVDP and HDR-ChipQA

```sh
video-compare --hdr --metrics cvvdp,hdr-chipqa \
  --metrics-options duration=2:roi=full:export=both \
  --qcs-range cvvdp=2:10 reference.mkv test.mkv
```

**ColorVideoVDP** compares the visual right with the visual left. Higher
JOD is better, with 10 for identical inputs. **M** uses the image model.
**Ctrl+M** and **Alt+M** run a single video comparison over the selected
pairs at the comparison rate. The trace shows each frame's distortion
after temporal filtering, expressed in JOD. Averaging this trace does
not reproduce the pooled video score. Use `-v` or export to inspect it.

The `cvvdp-display=auto` setting uses the following PixVQA display models.

| Comparison | Display | Signal sent to the model |
|---|---|---|
| Matching SDR | `standard_fhd` | Comparison RGB. Use `standard_4k` for the UHD viewing setup. |
| HLG on both sides at the default 1,000 nits and gamma 1.2 | `standard_hdr_hlg` | Original HLG codes. The display model applies its own HLG rendering. |
| PQ, mixed HLG/PQ, or custom HLG peak or gamma | `standard_hdr_pq` | Native PQ and any HLG rendered to PQ at each side's peak and gamma. |

For a common PQ rendering across a benchmark, set
`--metrics-options cvvdp-display=standard_hdr_pq`. This also works for
two HLG inputs. An incompatible display skips ColorVideoVDP. The worker
keeps HDR RGB at 16 bits per channel and uses the paired crop at its
actual size. Both dimensions must be at least 16 pixels. The temporal
filter can use several GiB at 4K.

**HDR-ChipQA** returns one raw regression score per selected side. Use
`nr-sides` and `roi` as for CVQA. Choose at least five regularly spaced
pairs and even dimensions of at least 52×52. The CPU extractor uses
limited-range 4:2:0, BT.709 for SDR and BT.2020 for HDR. HLG uses
the original HLG signal and is experimental. Scores can exceed 100.
There is no per-frame prediction or QCS for this model.

Both sides run concurrently and share up to eight CPU threads by default.
Use `threads=1` for serial processing. PixVQA keeps each side's worker
warm for five minutes of inactivity by default and clears the frame history
after each job. To prepare only the right side at startup, use
`--metrics-options nr-sides=right:preload=on`.

Both metrics require a worker that advertises them and the corresponding
[PixVQA model setup](https://github.com/pixop/pixvqa/blob/main/docs/LEARNED_METRICS.md).
The player uses the comparison frames in memory. Filters, cropping and
RGB conversion can change the result relative to the original files.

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
| Matching SDR | `vmaf_v1.0.16` | 1920×1080 at 3H or 5H, 3840×2160 at 1.5H or 3H |
| BT.2020 PQ, including HLG rendered to PQ | `hdr_vmaf_v1.1.8` | Same two exact sizes |

Viewing distance is measured in picture heights. The default is 3H at
1080p and 1.5H at 2160p. Set `--metrics-options vmaf-distance=5h` for
a more distant 1080p viewer or `vmaf-distance=3h` for the same relative
distance at both sizes. Unsupported combinations skip VMAF. With 3H
at 2160p, the model can return values up to 110.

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
buffer uses frames 0–31 and leaves 18 frames unused. With two to eight
predictions, the console shows each score in order, e.g.
`Samples(3.29, 3.35)`. Use `-v` or a [report](PIXVQA_EXPORT.md) for
the full series with start indices, timestamps and the unused frame count. The same 32 inputs use the same regression batch size even when
later windows are present.

For the original file-adapter cadence use
`--metrics-options simplevqa-step=native`. It requires eight complete
rounded-fps intervals, normally about eight seconds. Motion windows
overlap below 32 fps and leave gaps above 32 fps. At the end, a short
motion window repeats the last real picture. The model still only scores
complete spatial intervals.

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

Use a PixVQA worker with **FIPC/3.5**. Both the standalone worker and
the full CLI support `--frame-ipc-worker`. An incompatible worker stops
the measurement. Playback continues.

`video-compare --metrics help` queries the installed worker for presets,
individual metrics, settings and defaults. Add `--pixvqa PATH` to query a
specific executable. Discovery runs without loading model weights.
Without PixVQA on `PATH` the command lists the player settings and setup
instructions. Availability still depends on the model files, device and
input pictures.

These are the selections in the matching PixVQA release.

| Selection | Inputs and measurement |
|---|---|
| `psnr,ssim,msssim` | Converted comparison pixels with matching transfers and primaries. SDR/SDR, PQ/PQ and HLG/HLG are supported. |
| `vmaf` | Automatic SDR or HDR model for exact 1080p or 2160p pairs at a known rate. |
| `cambi` | [Banding per side](#cambi) for BT.709 SDR, PQ and HLG. Minimum 216×216. Lower is better. |
| `cvvdp` | ColorVideoVDP for matched SDR or HDR pairs, including HLG/PQ. |
| `hdr-chipqa` | Sequence only. One independent SDR, PQ or experimental HLG score per selected side. |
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
HUD, magnification and subtraction. **Shift+M** and **Ctrl+Shift+M** still
cycle display modes.

Use `--hdr --metrics builtin` for PQ-luminance comparisons of mixed SDR/HDR
pairs, BT.2020 SDR, Display P3 or linear-light inputs. The player preserves
the source tags for PixVQA. The FIPC/3.5 worker reports unsupported SDR
primaries or transfers as unavailable for the affected scores. To keep PSNR
and SSIM alongside the worker scores, use `--metrics builtin,auto`.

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

## Device selection

`device=auto` tries CUDA then CPU for CVQA-HDR-NR, SimpleVQA and
ColorVideoVDP. Choose `cpu` to force CPU or `cuda` (alias `gpu`) to
require CUDA. Native metrics and HDR-ChipQA run on CPU.

On Apple Silicon, use `--metrics-options device=mps` with a PixVQA
worker that supports experimental MPS. Use native arm64 Python with
MPS-enabled PyTorch and leave `PYTORCH_ENABLE_MPS_FALLBACK` unset or set
it to `0` before launch. The worker tests MPS inference on model load.
If it fails, the model is unavailable for that request. To verify the
device, use `-v` or check the exported model's `device` and `fallback`
fields for `mps` and `none`.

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
CAMBI, ColorVideoVDP and the other frame scores, plus XPSNR and HDR-ChipQA
in sequence modes. Use
`cvqa-hdr-nr` to select CVQA alone, or `nr` to include SimpleVQA on SDR
sequences. Select `simplevqa` explicitly to request it on the SDR side of
a mixed pair. `--libvmaf-options` controls the built-in FFmpeg filter.

| Setting | Default | Scope |
|---|---|---|
| `device` | `auto` | [Model device](#device-selection). Choose `cpu`, `cuda` (`gpu`) or experimental `mps`. For native-only jobs use `auto` or `cpu`. |
| `threads` | `0` | Automatic up to four logical CPUs for RGB24 conversion and eight for RGB48LE. The temporal meters default to at most four. An explicit integer from 1 to 256 also sets the model's CPU thread budget. |
| `roi` | `auto` | `auto` and `visible` compare the visible overlap. `full` uses the complete comparison area. NR uses each full active picture except with `visible`. All exclude known native-fit padding. |
| `preload` | `off` | `on` starts the worker after the first synchronized pair and warms selected models. |
| `cvvdp-display` | `auto` | [ColorVideoVDP display](#colorvideovdp-and-hdr-chipqa) for the comparison signal. |
| `vmaf-distance` | `auto` | [VMAF viewing distance](#hdr-and-sdr-vmaf) in picture heights, `1.5h`, `3h` or `5h`. |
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
conflict with `qcs=off`. The player checks syntax and general settings at
startup. Metric names, metric options and QCS eligibility are checked
when PixVQA connects, on the first measurement or during preload.

Only the command line or an explicitly chosen profile may supply
`--pixvqa` or enable exports. An automatic profile may specify `export=off`.
Use `--no-auto-options-file`
to ignore them. Without a path override, discovery considers only absolute
PATH entries and looks for `pixvqa` (`pixvqa.exe` on Windows). The program
is invoked directly with an argument vector. Use an explicit trusted path
when working with untrusted directories.

## Reading the result

The two timestamps identify the displayed frames at the start of the
measurement. A crop adds its corner coordinates. For example, after
**S** swaps the second rendition to the left, **M** can print

```text
PixVQA: [00:00:00.520|00:00:00.520] [Right 2] [swapped] PSNR(26.755), SSIM(0.98317), MS-SSIM(0.99666)
```

**Ctrl+M** and **Alt+M** add a frame count, duration and eligible QCS.
For example, a one-second capture can give

```text
PixVQA capture: [00:00:00.480|00:00:00.480] 25 frames (1.00 s)
  PSNR(40.212), QCS(51.2%)
  SSIM(0.98672), QCS(93.4%)
```

PixVQA takes the reference from the visual left. Built-in SDR VMAF
uses the visual right. No-reference scores follow the visual sides
independently. The result keeps the original order even if you swap
inputs or seek while a measurement is running.

### Verbose output

Use `-v` to inspect a measurement or diagnose an unavailable score.

* The request number links the PixVQA report to any built-in frame
  calculation. Each frame key contains its timestamp in microseconds
  and filter generation. The report also identifies the right rendition,
  source dimensions, comparison canvas and time shift.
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
  explicit reason. A `clamped` flag identifies the visual side with
  components or luminance outside the encoder range 0.005–10,000 nits.
* `input` names the scoring domain and `effective` identifies the transfer.
  For sample-domain PSNR and similarity metrics, full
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
  after failure. `-v` prints the selection, executable, version and
  capabilities, and includes the worker's own diagnostics.

## Development and verification

[Metrics options](../src/metrics_options.cpp) resolve user preferences.
[Playback jobs](../src/metrics_jobs.cpp) retain request context and route
reports. [The client](../src/pixvqa_client.cpp) clones reference-counted
frames and checks reply order on the worker thread. Only that thread uses
[the SDL pipes](../src/pixvqa_process.cpp). [Reply validation](../src/pixvqa_reply.cpp)
checks the negotiated inputs, sample coverage and summary fields against
[the worker catalog](../third_party/pixvqa/fipc_catalog.hpp) and job plan.
PixVQA selects models, validates predictions and computes pooled scores.

Startup and transfer inactivity have separate 5-second limits. Native
scoring allows 15 seconds. Model loading and inference each allow up to
105 seconds on the client. The worker has its own shorter timeouts for
the Python backend. Clean shutdown sends `QUIT` and allows 150 ms for
exit before termination and a bounded reap.

Cancellation stops new input. The client finishes any outstanding pair,
sends `CANCEL` after `ACCEPT` or `ACK`, and checks the final `DONE`. If it
already sent `END`, it drains the reply. The whole exchange has a
two-second cancellation deadline. A timeout or protocol error discards
the worker so the next request starts a fresh one.

`make check` runs the options, fake-process, timeout, malformed-reply,
resource-lifetime and retry tests without PixVQA. `make integration` also
presses **M** on a paused pair against a delayed fake worker. On a host
with the integration harness and FFmpeg, use a real binary as follows.

```sh
make check-pixvqa-ipc PIXVQA_BIN=/path/to/pixvqa
make check-pixvqa-playback PIXVQA_BIN=/path/to/pixvqa
# With the pinned CPU libvmaf, zimg and bundled models
# The CAMBI test also needs NumPy and the pinned vmaf executable
make check-pixvqa-cambi PIXVQA_BIN=/path/to/pixvqa VMAF_CLI=/path/to/vmaf
make check-pixvqa-vmaf PIXVQA_BIN=/path/to/pixvqa
make check-pixvqa-vmaf-uhd PIXVQA_BIN=/path/to/pixvqa
make bench-pixvqa-ipc PIXVQA_BIN=/path/to/pixvqa
make bench-pixvqa-vmaf PIXVQA_BIN=/path/to/pixvqa
# With the pinned CVQA model and Python environment installed
make check-pixvqa-cvqa PIXVQA_BIN=/path/to/pixvqa
make bench-pixvqa-cvqa PIXVQA_BIN=/path/to/pixvqa
# With both VMAF and CVQA available
make check-pixvqa-exports PIXVQA_BIN=/path/to/pixvqa
make check-pixvqa-exports-uhd PIXVQA_BIN=/path/to/pixvqa
# With SimpleVQA, CVQA and VMAF
make check-pixvqa-simplevqa PIXVQA_BIN=/path/to/pixvqa
# Use the Python environment with the pinned ColorVideoVDP package
make check-pixvqa-perceptual PIXVQA_BIN=/path/to/pixvqa \
  PIXVQA_TEST_PYTHON=/path/to/venv/bin/python PIXVQA_TEST_ARGS="--device cpu --chipqa"
```

`check-pixvqa-cambi` scores lossless 1080p ramps at 30 fps. It checks every
frame against libvmaf within 0.000001, including HLG rendered at 600 and
1,000 nits, native PQ and a twelve-frame capture from a six-frame buffer.
The test also checks CSV and JSON, one-sided scoring and reuse of the
VMAF input when both metrics use the same crop.

The perceptual test drives **M**, **Ctrl+M** and **Alt+M** on HLG and PQ
motion clips, including both mixed orders and explicit PQ rendering.
It compares the exports with an independent full-video prediction, checks
QCS and continues a 12-pair capture beyond the six-pair buffer. Omit
`--chipqa` to test ColorVideoVDP alone. Select `--device cuda` or
`--device mps` for accelerator testing. The full-video reference runs
on the selected device with a 0.0001 absolute tolerance for frame and
pooled scores. MPS also checks against CPU. For PQ output, including
HLG rendered to PQ, the CPU limits are 0.002 per frame, 0.0005 pooled
and 0.003 QCS points to accommodate FP32 PQ decoding differences
measured on Apple M3. The other MPS comparisons against CPU use 0.0001.

For the combined VMAF and ColorVideoVDP tests set `PIXVQA_TEST_ARGS`
to `"--device cuda --vmaf hd"` (1080p30 at 5H) or
`"--device cuda --vmaf uhd"` (2160p60 at 3H).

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

File scores can differ when a player decodes YUV into RGB and the worker
reconstructs 4:2:0. In a six-frame 2160p PQ Meridian check, the mean
VMAF score shifted by 0.091 points after this round trip. The worker and
libvmaf agreed within 0.000001 on independently reconstructed samples
for both Meridian and a 2160p HLG5 excerpt.

The playback checks also drive **Alt+M** and **Ctrl+M** with lossless
HLG and PQ fixtures. The 50-frame HLG input alternates two gray levels
only at the six scheduled midpoints and is black elsewhere. The CVQA
test checks every calibrated sample against the file adapter, including
the swapped, partial capture starting at frame 16. With bounds 7 to 8,
the HLG result is about 78.8354% QCS and the pooled score is about
7.78864. This distinguishes averaging calibrated samples from applying
the calibration to the raw mean.

### Qualifying an installed worker

Point the test suite at the extracted executable. Use Python 3 and FFmpeg
with 10-bit libx264. Install `psutil` to sample host memory and check for
worker processes after shutdown. The smoke suite needs VMAF and CAMBI.
The other suites also need CVQA-HDR-NR and SimpleVQA. To test an
accelerator, select a case or suite that runs learned models.

```sh
export PIXVQA_BIN="/path/to/bin/pixvqa"
make qualify-pixvqa
make qualify-pixvqa PIXVQA_TEST_ARGS="--suite release --device cpu --output /tmp/qa-cpu"
make qualify-pixvqa PIXVQA_TEST_ARGS="--suite benchmark --device cuda --output /tmp/qa-cuda"
# Apple Silicon, 64 SDR frames with CVQA and SimpleVQA
make qualify-pixvqa PIXVQA_TEST_ARGS="--case fixed-64 --device mps --compare-cpu"
```

With `--device mps` or `--device cuda`, add `--compare-cpu` to repeat
learned cases on CPU. The test compares capture samples and pooled scores
on the same timeline and requires absolute differences below 0.0001.
See `max_cpu_delta` in `results.json` and the reference exports under `cpu/`.

Each run creates a new directory and prints its path. Keep `results.json`,
the player logs and both report formats together. Add `--case live` to
run just the ten-second capture with a 50-frame buffer. The optional
`PIXVQA_EXPORT_VERIFIER` above records worker replies except during the
restart test, which connects directly to the worker.

* `smoke` checks all three shortcuts on SDR, PQ and mixed HLG/PQ inputs.
  It also checks preview exposure and missing learned models.
* `release` adds 1080p30 clips with a known quality drop, a cancelled
  capture and restart, and 2160p clips at integer and fractional rates.
  The large buffer test retains 300 pairs, about 7 GiB of HDR pixels
  before decoder, worker and model allocations. Use a host with room for
  the full test. Normal playback keeps the configured buffer size.
* `benchmark` combines VMAF, CVQA at 0.25-second intervals and SimpleVQA
  at 32, 64, 128 and 256 frames. Run one benchmark at a time. Capture
  throughput includes report generation. SDL presentation times, where
  available, use the test renderer.

For the 300-pair SDR case, expect 300 VMAF scores, ten CVQA samples per
side and nine fixed-step SimpleVQA predictions per side. Native sampling
gives ten SimpleVQA predictions per side. The suite compares timestamps,
samples and summaries including QCS. A full buffer and a timed capture
must agree over the same interval. Validate physical HDR output separately.

### Single-pair performance

The standalone PixVQA worker (`f556ae9`) ran on Ubuntu 24.04 with an i7-13700K,
SDL 3.4.20 and automatic worker thread selection. The benchmark uses
preallocated pictures and excludes decode and presentation. Each cell
shows **mean / p95 in milliseconds** over 20 warm requests. The pipe test
transfers the same volume of data to a process that acknowledges receipt.
The HDR tests use unequal HLG and PQ ramps. VMAF flushes on every request.

| Work | 1920 × 1080 | 3840 × 2160 |
|---|---:|---:|
| Pipe only, RGB24 | 2.6 / 3.0 | 11.7 / 13.0 |
| Pipe only, RGB48 | 6.0 / 6.4 | 22.3 / 24.2 |
| RGB24 and PSNR | 16.4 / 17.0 | 67.6 / 70.6 |
| RGB24 and PSNR, SSIM, MS-SSIM | 48.1 / 55.0 | 197.7 / 206.1 |
| RGB24 and VMAF | 55.8 / 62.3 | 204.0 / 222.0 |
| RGB48 and PU21-PSNR | 106.3 / 117.1 | 414.4 / 438.2 |
| RGB48 and all three PU21 scores | 146.3 / 167.1 | 558.0 / 573.3 |
| RGB48 and HDR VMAF | 119.9 / 132.1 | 449.5 / 484.6 |

The first 4K PU21 group took 606 ms, including process startup. The
caller's warm p95 for submitting that job was 25 µs. Scoring takes
place asynchronously. For SDR, the worker used AVX2 and FMA. With
scalar kernels the same 4K PSNR, SSIM and MS-SSIM group took 1,406 ms
at p95.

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

On the same host with one RTX 5080, `bench-pixvqa-cvqa` timed 40 warm
pairs per case. The first request including model initialization took
3.8–3.9 seconds. Warm p95 covers submission through receipt of both
estimates with `--metrics nr`. Decode, presentation and paired metrics
are outside this timing.

| Transfer | 1920 × 1080 p95 | 3840 × 2160 p95 |
|---|---:|---:|
| SDR | 31.7 ms | 60.0 ms |
| PQ | 40.2 ms | 96.2 ms |
| HLG | 73.0 ms | 215.5 ms |

### Sequence performance

On that host the 1080p30 benchmark with VMAF, CVQA every 0.25 seconds
and fixed-step SimpleVQA processed 11.4–11.8 pairs/s on CPU and
25.3–26.2 pairs/s with CUDA for the learned models. The warm captures
used 32 to 256 buffered pairs. At 256 pairs the combined resident memory
of the player and its workers peaked at 5.5 GiB on CPU and 6.4 GiB with
CUDA, plus 1.6 GiB of device memory. Allow time for analysis when
playback is faster than processing.

### Protocol compatibility

PixVQA documents FIPC/3.5 in `docs/FRAME_IPC.md`. See the [complete
exchange](../tests/fixtures/fipc35.golden) for two RGB24 pairs. The
player reads `METRIC`, `PRESET` and `OPTION` records once per worker
process. Each job supplies the picture geometry and settings. PixVQA
returns a plan or reason for each metric and side. The player uses
`next` on `ACCEPT` and `ACK` to include the requested independent crops,
always bounded by the validated local picture regions.

Adding a model or metric that fits the existing input and result types
requires only a PixVQA update. Change the shared protocol headers when
introducing a new wire capability. The extension test advertises four
unfamiliar metrics, a preset and an option to the built client. It checks
selection, display, partial results and both export formats.

```sh
make check-pixvqa-contract PIXVQA_SOURCE=/path/to/pixvqa
make check-pixvqa-extension
```

Setting `PIXVQA_SOURCE` also enables this check in `check-pixvqa-ipc`.
