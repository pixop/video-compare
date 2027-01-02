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

    video-compare patterns/gamut-709.mkv patterns/gamut-2020.mkv
    video-compare --hdr --vectorscope-window patterns/gamut-709.mkv patterns/gamut-2020.mkv

Both clips use BT.2020 PQ. The filenames describe the colors in the picture.
The dot follows red clockwise by one tick per frame. Each keyframe puts it
on a long tick.

- **Default SDR playback** — The wheels and patches should look identical.
  Press `0` to check for a black difference image. The match targets the default
  8-bit conversion to BT.709 with `zscale` at 500 nits. Other conversion settings
  or rounding differences between FFmpeg builds can leave small residuals.
- **HDR vectorscope** — With the second command, the right pane should show
  a continuous hexagon. The six fixed patches put bright dots in the 58% PQ
  target boxes. The left trace stays closer to the center. This also works
  on an SDR display because the scope reads the signal before preview mapping.
- **Native HDR** — Move the divider across the patches and the outer ring.
  The wheels share the inner disk from gray to BT.709 at half the radius.
  The right wheel continues through P3-D65 at three quarters of the radius
  and reaches BT.2020 at the rim. Press `0` to see where they differ. The
  visible difference depends on the display's gamut and color management.

The BT.2020 patches use the vectorscope's 58% PQ bar reference (593/1023 on
each active RGB channel). The generator interpolates 720 hues in PQ so the
trace stays connected near the primaries. It limits P3 colors to BT.2020
and holds the outer eight pixels at full saturation.

For the left clip, the generator converts each color to linear BT.709,
clips negative channels to zero and converts back to BT.2020 PQ. It chooses
nearby 10-bit codes that give the same SDR pixel while keeping the BT.2020
rim on the intended vectorscope bins. The two colors can differ in luminance
as well as saturation in HDR.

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

To compare two interpretations of the same signal, use `__` to repeat the left input.

    video-compare --hdr --hlg-peak-nits 600:1000 patterns/luminance-hlg.mkv __
    video-compare --hdr --sdr-white-nits 100:203 patterns/luminance-sdr.mkv __

Press `P` at (592, 192). The HLG step should read roughly 138 nits on the left and
203 on the right. For SDR, the right side should measure 2.03 times the left.
In both comparisons the RGB and YUV codes should match. Press `S` to swap the
readings or `0` to see the luminance difference.

To check a per-file override, open the same clip three times. Only the first
right input uses 600 nits. Press `Tab` to switch to the second right input.
Both sides should then match at the default 1,000-nit peak.

    video-compare --hdr __ patterns/luminance-hlg.mkv::hlg-peak-nits=600 __

## Regeneration

Install NumPy and Pillow for Python 3 and put FFmpeg with `zscale`, 10-bit
libx265 and ffprobe on your path. The generator uses the repository's
embedded Source Code Pro font.

    python3 patterns/generate.py

All clips use 960×540 limited-range 10-bit lossless HEVC in Matroska.
The luminance clips use 4:2:0. The gamut pair uses 4:4:4 to keep colors from
bleeding across edges during SDR conversion. Use software decoding if your
hardware decoder lacks HEVC 4:4:4 support.

Before replacing the files, the generator checks the stream and color tags,
every timestamp and keyframe flag, and the decoded YUV samples. It also checks
that the two gamut clips produce identical 8-bit SDR pixels over all 180 frames.
