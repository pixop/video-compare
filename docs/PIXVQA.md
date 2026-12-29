# Using PixVQA with video-compare

By default, **M** prints the built-in frame metrics. PixVQA is optional.
With PixVQA you can also measure a sequence, compare HDR encodes with VMAF
or score each video independently without a reference.

## Get started

Install [PixVQA](https://github.com/pixop/pixvqa) separately. Use the
standalone worker or a full build with [FIPC/3.5](PIXVQA_IPC.md#current-scope).
When extracting a worker archive, keep `bin` and `share` together.
Add `bin` to `PATH` or pass `--pixvqa /path/to/bin/pixvqa`.
Packages marked `no-vmaf` omit VMAF and CAMBI.

Install [learned models](PIXVQA_IPC.md#no-reference-estimates) separately.
All four can run on CPU. To use an existing installation, point
`PIXVQA_LEARNED_CONFIG` at its `learned_metrics.local.toml`.

Try an SDR pair first. This example needs no learned models.

```sh
video-compare --metrics psnr,ssim,msssim reference.mp4 encode.mp4
```

| Press | Measure |
|---|---|
| **M** | The displayed frame pair. |
| **Ctrl+M** | All synchronized pairs in the buffer, oldest first. |
| **Alt+M** | Ten seconds of video starting at the displayed pair. |

Results appear on screen and in the console. Repeat **Ctrl+M** or **Alt+M**
to cancel. If a timed capture needs more frames, press **Space** to play
forward. To change the capture length, add `--metrics-options duration=5`
for five seconds.

Use `--metrics auto` to let PixVQA choose metrics by video format. To keep the built-in
frame scores too, use `--metrics builtin,auto`. To list the metrics,
presets and settings from your installation, run `video-compare --metrics help`.
Include `--pixvqa /path/to/bin/pixvqa` if the worker is outside `PATH`.

## Compare HLG and PQ

Put the reference on the **left**. Use `--hdr` even on an SDR display.

```sh
video-compare --hdr --metrics vmaf,nr --metrics-options roi=full \
  reference-hlg.mkv encode-pq.mkv
```

Press **Alt+M** during playback. You get one HDR VMAF score for the pair
and a CVQA-HDR-NR score for each side. PixVQA [renders HLG to PQ](PIXVQA_IPC.md#how-hlg-is-handled)
using each input's peak and system gamma. Preview exposure does not affect scores.

- **VMAF** needs a known frame rate, a 1920×1080 or 3840×2160 comparison area
  and a PixVQA build with the [VMAF models](PIXVQA_IPC.md#hdr-and-sdr-vmaf).
  For other HDR sizes, try `--metrics pu21,nr`.
- **[CVQA-HDR-NR](PIXVQA_IPC.md#no-reference-estimates)** needs two complete
  sample intervals for a sequence score. The default is one second per
  interval. For short buffers, try
  `--metrics-options roi=full:cvqa-interval=0.25`.

## Check for banding

```sh
video-compare --hdr --metrics cambi left-hlg.mkv right-pq.mkv
```

[CAMBI](PIXVQA_IPC.md#cambi) measures banding on each side. **Lower is better.**
Use **M** for one frame or **Ctrl+M** and **Alt+M** for the average over
the buffer or capture. It also works on SDR. Use
`--metrics-options nr-sides=right` to measure just the encode.

## Compare HDR at other sizes

```sh
video-compare --hdr --metrics cvvdp,hdr-chipqa \
  --metrics-options roi=full:duration=2 reference.mkv encode.mkv
```

**M** gives a ColorVideoVDP image score in JOD. **Ctrl+M** and **Alt+M**
use motion across the buffer or capture and also give one HDR-ChipQA score
per side. HDR-ChipQA needs five frames and its HLG support is experimental.
Use `--metrics cvvdp` for the pair alone. See [display selection and
scoring](PIXVQA_IPC.md#colorvideovdp-and-hdr-chipqa).

## Score a short SDR clip

```sh
video-compare -f 64 -a on --metrics nr --metrics-options cvqa-interval=0.25 \
  reference.mp4 encode.mp4
```

Press **Ctrl+M** once all 64 frames are looping. On SDR, `nr` selects
CVQA-HDR-NR and SimpleVQA. Each side gets two [SimpleVQA predictions](PIXVQA_IPC.md#xpsnr-and-simplevqa),
their mean and a [quality consistency score (QCS)](PIXVQA_IPC.md#how-to-read-qcs).
With 32 frames you get one prediction per side. QCS needs at least two.
Use `--qcs-range simplevqa=3:4` to change the bounds for QCS without
changing the predictions.

Use `--metrics simplevqa` for SimpleVQA alone or `--metrics vmaf,nr` to
include VMAF. See [how to compare CVQA estimated MOS with SimpleVQA](PIXVQA_IPC.md#comparing-cvqa-estimated-mos-with-simplevqa)
for help interpreting the two no-reference scores.

## Try MPS on Apple Silicon

The default `device=auto` uses CPU on Apple Silicon. For experimental
[GPU acceleration](PIXVQA_IPC.md#device-selection) with native macOS
PyTorch, run the short SDR comparison with `device=mps`.

```sh
video-compare -v -f 64 -a on --metrics nr \
  --metrics-options device=mps:cvqa-interval=0.25 reference.mp4 encode.mp4
```

Press **Ctrl+M** once the buffer fills. Look for `cvqa-device=mps` and
`simplevqa-device=mps` in the console. ColorVideoVDP also accepts `device=mps`.

## Choose the area and save results

By default, paired metrics use the visible overlap and no-reference metrics
use each video's full active picture. Choose `roi=visible` to score what you
zoomed in on or `roi=full` to keep measurements independent of zoom.

Combine settings with a colon, for example `--metrics-options roi=full:export=both`.
Each measurement then writes [CSV and JSON reports](PIXVQA_EXPORT.md) in
the current directory. Use `-v` to print individual samples and model details.

See the [PixVQA reference](PIXVQA_IPC.md) for input requirements, sampling,
[options and profiles](PIXVQA_IPC.md#options-and-profiles) and worker compatibility.
