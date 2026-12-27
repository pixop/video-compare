# Optional PixVQA frame metrics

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

## Current scope

Use a PixVQA executable that accepts `--frame-ipc-worker`. FIPC/3.1
supports RGB24 and RGB48LE. This client can still send SDR RGB24 to a
3.0 worker. RGB48 requires 3.1 and the FIPC/2 experiments are incompatible.
All current frame scores run on CPU without a client ML runtime or CUDA.

| Selection | Inputs and measurement |
|---|---|
| `psnr,ssim,msssim` | Converted comparison pixels with matching transfers and primaries. SDR/SDR, PQ/PQ and HLG/HLG are supported. |
| `pu21` | All three full-resolution display-light scores for PQ and HLG, including PQ/HLG comparisons. |
| `pu21-psnr` | PU21-encoded RGB, pooled mean square error, nominal peak 256. Perfect agreement gives `inf`. A large HDR difference can give a negative dB value. |
| `pu21-ssim`, `pu21-msssim` | PU21-encoded BT.2020 photometric luminance, with the same Gaussian windows and pooling as the PixVQA file CLI. |

With `--hdr` the comparison frames remain in the original transfer even
when playback uses an SDR preview. Specify `--hdr-output sdr` to force
that preview. The response to **M** is independent of preview exposure,
HUD, magnification and subtraction. For mixed SDR/HDR material select
`--metrics builtin` for PQ-luminance comparison. **Ctrl+M** and **Alt+M**
are reserved for sequence actions. **Shift+M** and **Ctrl+Shift+M** still
cycle display modes.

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
49151 encodes as PQ 38060 and 35435 respectively. The worker does not
yet offer model inference on the rendered PQ.

## Options and profiles

| Argument | Behavior |
|---|---|
| `--metrics LIST` | Comma-separated names. Default `builtin`. Use `auto` for transfer-based selection or list individual metrics. Names are case-sensitive. Duplicate selections run once. |
| `--metrics-options SETTINGS` | Colon-separated `key=value` settings. |
| `--qcs-range RANGES` | Validate sequence quality bounds such as `psnr=30:50,ssim=0.8:1`. No frame QCS is calculated. |
| `--pixvqa PATH` | Explicit executable file. Implies `--metrics auto` if the selection was omitted. An explicit `builtin` selection still disables PixVQA. |

The `auto` preset requests `psnr,ssim,msssim,vmaf` for two SDR frames
and `pu21-psnr,pu21-ssim,pu21-msssim,vmaf` for HDR. Selection follows
the frames after filtering. Two SDR inputs still get SDR metrics with
`--hdr` or `--10-bpc`. `all` includes sample and no-reference requests.
The player recognizes `nr`, `vmaf`, `xpsnr`, `cvqa-hdr-nr` and `simplevqa`
for profiles. The current worker returns a reason for unavailable scores
including VMAF. Use an explicit list or `pu21` to request only implemented
scores. `--libvmaf-options` controls the built-in FFmpeg filter.

| Setting | Default | Scope |
|---|---|---|
| `device` | `auto` | `auto` and `cpu` use native CPU. `gpu`, `cuda` and `mps` are explicit requests and currently give `unsupported-device`. |
| `threads` | `0` | Automatic up to four logical CPUs for RGB24 and eight for RGB48LE. An explicit integer from 1 to 256 sets the native thread budget for kernels that support it. |
| `roi` | `auto` | `auto` and `visible` compare the visible overlap. `full` uses the complete comparison area. All exclude known native-fit padding. |
| `preload` | `off` | `on` starts the eligible worker asynchronously at playback startup. Default starts it on the first request. |
| `duration`, `cvqa-interval` | `10`, `1` | Positive finite seconds reserved for timed capture and sequence sampling. |
| `nr-sides` | `both` | `both`, `left` or `right` reserved for no-reference scoring. |
| `qcs` | `on` | `on` or `off` reserved for eligible sequences. |

Preferences in `video-compare.opt` come first, followed by explicit
`-o/--options-file` profiles in order, then command-line arguments. Later
lists replace earlier lists. Later settings and ranges override by key.
Contradictory assignments in one value are errors. Bounds must be finite,
strictly increasing and for selected QCS-eligible metrics. `simplevqa`
has no per-sample QCS range. Explicit ranges conflict with `qcs=off`.

Only a command line or explicitly chosen profile may supply `--pixvqa`.
Automatic files cannot choose an executable. Use `--no-auto-options-file`
to ignore them. Without a path override, discovery considers only absolute
PATH entries and looks for `pixvqa` (`pixvqa.exe` on Windows). The program
is invoked directly with an argument vector. Use an explicit trusted path
when working with untrusted directories.

## Reading the result

An example after **S** swaps the second rendition to the left is

```text
PixVQA #2 reference=right-2[520000:1] test=left[520000:1] roi=320x180+0+0 ref-color=bt709 test-color=bt709 converted-comparison-pixels=rgb24->bt709-limited-420p8 cpu psnr=26.7545013 ssim=0.983172886 msssim=0.996655644
```

* The number identifies the request. Each bracket identifies the requested
  frame by timestamp in microseconds and filter generation. The original
  input names and one-based right rendition survive later swaps or seeks.
  PixVQA treats visual left as reference. Historical built-in SDR VMAF
  uses visual right as reference. Combined reports label both directions.
* `roi=WIDTHxHEIGHT+X+Y` uses comparison-canvas coordinates. The player
  retains the aligned post-filter frames and sends the selected packed
  rows after range conversion and input gain. `roi=auto` uses the visible
  paired region. `roi=full` uses the entire common active picture.
  Native-fit bars and row padding are always excluded. For future
  no-reference scoring the player also records each separate picture,
  cropped to its own viewport only with `roi=visible`.
* `ref-color` and `test-color` follow the visual sides. Verbose output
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
have separate 5-second limits. Scoring allows 15 seconds. Clean shutdown
sends `QUIT` and allows 150 ms for exit before termination and a bounded
reap. Cancellation during an incomplete exchange discards the session.

`make check` runs the options, fake-process, timeout, malformed-reply,
resource-lifetime and retry tests without PixVQA. `make integration` also
presses **M** on a paused pair against a delayed fake worker. On a host
with the integration harness and FFmpeg, use a real binary as follows.

```sh
make check-pixvqa-ipc PIXVQA_BIN=/path/to/pixvqa
make check-pixvqa-playback PIXVQA_BIN=/path/to/pixvqa
make bench-pixvqa-ipc PIXVQA_BIN=/path/to/pixvqa
```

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

The canonical protocol lives in PixVQA's `docs/FRAME_IPC.md`. Keep
[the protocol header](../third_party/pixvqa/fipc.hpp) and
[the picture header](../third_party/pixvqa/fipc_frame.hpp) byte-identical
to their counterparts in `include/pixvqa`. Keep the two golden exchanges
(`fipc3.golden` and `fipc31.golden`), `hlg_pq.tsv` and
`tests/hlg_validation.hpp` synchronized. The generator is
`tests/hlg_reference.py` in PixVQA.
