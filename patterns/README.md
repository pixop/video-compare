# Animated reference patterns

Run the examples from the repository root. The five clips are ready to play in a
source checkout. They are excluded from release packages and source archives.

## Keyframe navigation

Each six-second clip contains 180 frames at 30 fps, numbered 000 to 179.
Pause with `Space` and press `Ctrl+Shift+D` or `Ctrl+Shift+A` to jump to the
next or previous keyframe. Each second starts a closed GOP.

| Time | 0 s | 1 s | 2 s | 3 s | 4 s | 5 s |
|---|---:|---:|---:|---:|---:|---:|
| Frame | 000 | 030 | 060 | 090 | 120 | 150 |

Use `Shift+D` and `Shift+A` to step one frame at a time. Press `3` to hide the HUD.

## Wide color gamut

    video-compare --hdr --vectorscope-window patterns/gamut-709.mkv patterns/gamut-2020.mkv

Both clips use BT.2020 PQ. The filename describes the gamut of the colors in
the picture. The wheel and the six fixed patches target 40 nits of luminance.

- The wheels match from the gray center to half the radius, where both reach
  BT.709 saturation. The left wheel holds that saturation out to the rim.
- The right wheel continues through P3 primaries with D65 white at three quarters
  of the radius, then reaches BT.2020 at the rim. P3 colors are limited to the
  BT.2020 gamut.
- The dot follows red clockwise by one tick per frame. Each keyframe puts it
  on a long tick. Zoom in on the rim at twelve o'clock to watch the vectorscope
  trace change as different hues pass through the visible region.

Press `0` to see differences in the outer ring and the patches. The inner disk
should stay dark. Chroma subsampling can soften boundaries. The SDR preview
compresses saturated colors to fit BT.709, so use the vectorscope to inspect
colors beyond your display's gamut.

## Luminance

    video-compare --hdr --waveform-window patterns/luminance-sdr.mkv patterns/luminance-pq.mkv
    video-compare --hdr --histogram-window patterns/luminance-pq.mkv patterns/luminance-hlg.mkv

The steps and logarithmic ramp share the same targets. SDR uses BT.709 with
ideal-black BT.1886 and 100-nit white. HLG uses a 1,000-nit reference display
with system gamma 1.2. The steps above each limit merge into a plateau. PQ
extends to 10,000 nits. The moving spot targets 1,000 nits before clipping and
advances five pixels per frame.

These are the limited-range 10-bit Y′ codes at the centers of the steps.
Both chroma channels are 512 throughout.

| Target (nits) | 0 | 0.01 | 0.1 | 1 | 10 | 50 | 100 | 203 | 400 | 1,000 | 4,000 | 10,000 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| SDR | 64 | 83 | 113 | 193 | 400 | 720 | 940 | 940 | 940 | 940 | 940 | 940 |
| PQ | 64 | 83 | 119 | 195 | 327 | 450 | 509 | 573 | 636 | 723 | 855 | 940 |
| HLG | 64 | 77 | 97 | 149 | 287 | 499 | 616 | 721 | 816 | 940 | 940 | 940 |

Press `P` inside a step to read luminance after conversion to RGB48. The
100-nit step is centered at pixel (517, 192). Allow for
10-bit rounding and FFmpeg's range conversion. For example, PQ code 509
represents about 99.91 nits. With libswscale 7.5.100 on Linux, `P` reported
97.98 nits for that step. Preview exposure does not affect the reading.

## Regeneration

Install NumPy and Pillow for Python 3 and put FFmpeg with 10-bit libx265 and
ffprobe on your path. The generator uses the repository's embedded Source Code
Pro font.

    python3 patterns/generate.py

The generator encodes 960×540 limited-range 10-bit 4:2:0 samples as lossless
HEVC Main 10 in Matroska. It checks the stream and color tags, every timestamp
and keyframe flag, then compares the decoded samples with the generated YUV
data before replacing the five files. Encoder and font library versions can
affect the resulting files.
