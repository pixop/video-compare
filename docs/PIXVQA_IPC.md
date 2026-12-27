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

## Current scope

This first version accepts SDR RGB24 pairs and scores PSNR, SSIM and
MS-SSIM on CPU. It requires a PixVQA build with `--frame-ipc-worker` and
FIPC/3.0. The FIPC/2 experiments are incompatible. There is no client-side
ML runtime or CUDA requirement. The standalone PixVQA CLI supports additional
metrics that are still unavailable through this worker.

For `--hdr` and `--10-bpc` use `--metrics builtin`. The HDR analysis frames
remain RGB48 even with an SDR preview. The player never sends an HDR
preview as an SDR substitute. **Ctrl+M** and **Alt+M** are reserved for
future sequence actions. **Shift+M** and **Ctrl+Shift+M** still cycle
display modes.

## Options and profiles

| Argument | Behavior |
|---|---|
| `--metrics LIST` | Comma-separated names. Default `builtin`. Use `auto` for the SDR PixVQA preset or list individual metrics. Names are case-sensitive. Duplicate selections run once. |
| `--metrics-options SETTINGS` | Colon-separated `key=value` settings. |
| `--qcs-range RANGES` | Validate sequence quality bounds such as `psnr=30:50,ssim=0.8:1`. No frame QCS is calculated. |
| `--pixvqa PATH` | Explicit executable file. Implies `--metrics auto` if the selection was omitted. An explicit `builtin` selection still disables PixVQA. |

The SDR `auto` preset requests `psnr,ssim,msssim,vmaf`. VMAF currently
returns `unavailable(unsupported-metric)`. The built-in VMAF option
`--libvmaf-options` still controls only the FFmpeg filter. Additional
presets `nr`, `pu21` and `all` and names `vmaf`, `xpsnr`, `pu21-psnr`,
`pu21-ssim`, `pu21-msssim`, `cvqa-hdr-nr` and `simplevqa` are recognized
for profiles. Unavailable frame requests get a reason. The player keeps
every successful score. No learned, HDR or temporal score is inferred from
an SDR measurement.

| Setting | Default | Scope |
|---|---|---|
| `device` | `auto` | `auto` and `cpu` use native CPU. `gpu`, `cuda` and `mps` are explicit requests and currently give `unsupported-device`. |
| `threads` | `0` | Automatic up to four logical CPUs. An explicit integer from 1 to 256 sets the native thread budget for kernels that support it. |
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
PixVQA #2 reference=right-2[520000:1] test=left[520000:1] roi=320x180+0+0 rgb24->bt709-limited-420 cpu psnr=26.7545013 ssim=0.983172886 msssim=0.996655644
```

* The number identifies the request. Each bracket identifies the requested
  frame by timestamp in microseconds and filter generation. The original
  input names and one-based right rendition survive later swaps or seeks.
  PixVQA treats visual left as reference. Historical built-in SDR VMAF
  uses visual right as reference. Combined reports label both directions.
* `roi=WIDTHxHEIGHT+X+Y` uses comparison-canvas coordinates. The worker
  receives packed rows from the filtered frames before overlays. It converts
  full-range RGB24 to limited-range BT.709 8-bit YUV420 and runs the native
  kernels on all three planes. The result can differ from built-in grayscale
  scores or from the original media before conversion.
* Width and height must be even. SSIM and MS-SSIM require at least 22 pixels
  on each axis. A single side may have at most 8,192 pixels per axis and
  26,542,080 bytes. An odd crop is never silently resized. Try `roi=full`
  when the zoomed region is too small or odd.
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

The benchmark times a pipe-only receiver and the real CPU worker separately
at 1080p and 2160p. It uses preallocated synthetic frames, a cold request
and repeated warm requests. The RGB48 row measures only transport of that
byte volume. It excludes conversion, HDR scoring, decoding and playback.

On one Linux x86-64 i7-13700K host with SDL 3.4.20 and the default native
thread selection, three runs gave the following times in milliseconds per
pair. Each cell is the range of three means, with 20 warm transfers or five
warm scoring requests per run. These figures characterize this machine.

| Work | 1920 × 1080 | 3840 × 2160 |
|---|---:|---:|
| Pipe only, RGB24 | 2.1–2.7 | 11.5–11.9 |
| Pipe only, RGB48 byte volume | 4.9–5.0 | 21.5–23.0 |
| RGB24 and CPU PSNR | 16.0–16.5 | 65.1–66.2 |
| RGB24 and all three CPU metrics | 44.9–46.7 | 196.4–199.7 |

The first request for all three metrics took 111–114 ms at 1080p and
399–407 ms at 2160p, including worker startup. At 2160p the warm CPU path
handled about five pairs per second. Collecting 30 pairs per second at that
resolution will require a sampling policy or more scoring throughput.

The canonical protocol lives in PixVQA's `docs/FRAME_IPC.md`. Keep the
[MIT-licensed wire header](../third_party/pixvqa/fipc.hpp) byte-identical
to `include/pixvqa/fipc.hpp` and the [golden exchange](../tests/fixtures/fipc3.golden)
identical to `tests/fixtures/fipc3.golden` there. The fixture verifies both
record order and raw bytes across the two projects.
