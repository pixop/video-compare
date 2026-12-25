# <img src="https://github.com/user-attachments/assets/da615466-683e-4cc5-8380-32a98d743ba0" alt="Logo" width="32"/>&nbsp; video-compare

[![GitHub release](https://img.shields.io/github/release/pixop/video-compare?v=2)](https://github.com/pixop/video-compare/releases)

Split-screen video comparison tool written in C++14, utilizing FFmpeg libraries and SDL3. It provides
interactive navigation and playback controls, along with various analysis tools and customizable display options.

`video-compare` can be used to visually compare the impact of codecs, resizing algorithms, and other modifications
on two video files played in sync. The tool is versatile, allowing videos of differing resolutions, frame rates,
scanning methods, color formats, dynamic ranges, input protocols, container formats, codecs, or durations.

Thanks to FFmpeg's flexibility, `video-compare` is also capable of comparing images or image sequences.

## Installation

### Arch Linux

Install [via AUR](https://aur.archlinux.org/packages/video-compare):

```sh
git clone https://aur.archlinux.org/video-compare.git
cd video-compare
makepkg -sic
```

### Homebrew

Install [via Homebrew](https://formulae.brew.sh/formula/video-compare):

```sh
brew install video-compare
```

For more advanced use cases, it is also recommended to install [ffmpeg-full](https://formulae.brew.sh/formula/ffmpeg-full)
instead of the default FFmpeg:

```sh
brew install ffmpeg-full
```

The standard formula is somewhat minimal, while `ffmpeg-full` adds broader codec and format support (e.g., JPEG XL).

### Pre-compiled Windows 10 binaries

Pre-built Windows 10 x86 64-bit releases are available from [this page](https://github.com/pixop/video-compare/releases).
Download and extract the .zip-archive on your system, then run `video-compare.exe` from a command prompt.

### Compile from source

[Build it yourself](#build).

## GUI Launchers

### Windows

[Video-Compare GUI](https://github.com/TetzkatLipHoka/VideoCompareGUI) provides a graphical frontend with `video-compare` bundled, so no separate installation is required. Other community options include integration with **Beyond Compare** or **Total Commander**; see the [discussion](https://github.com/pixop/video-compare/issues/81).

### macOS

[Video-Compare GUI (macOS)](https://github.com/suomi35/VideoCompareGUI) is a native macOS frontend with drag-and-drop file selection, graphical configuration, and live command previews. It requires `video-compare` to be pre-installed.

## Screenshots

Visual compare mode:
![Visual compare mode](docs/images/screenshot_1.jpg?raw=true)

Subtraction mode (plus time-shift, 200% zoom, and magnification):
![Subtraction mode"](docs/images/screenshot_2.jpg?raw=true)

Vertically stacked mode:
![Stacked mode"](docs/images/screenshot_3.jpg?raw=true)

## Usage

By default, video-compare follows the operating system's display scaling. This is useful for
viewing HD 1080p videos on high-DPI displays:

    video-compare video1.mp4 video2.mp4

Enable high-DPI mode to display video pixels "1-to-1" where possible. Useful for e.g.
displaying UHD 4K video on a Retina 5K display:

    video-compare -d video1.mp4 video2.mp4

Increase bit depth to 10 bits per color component (8 bits is the default). Fidelity is increased while
performance takes a hit. Significantly reduces visible banding on systems with a higher grade display
and driver support for 30-bit color:

    video-compare -b video1.mp4 video2.mp4

Use a specific window size instead of deriving the window size from the video dimensions. The video
frame will be scaled to fit. If either width or height is left out, the missing value will be calculated
from the other specified dimension so that aspect ratio is maintained. Useful for downscaling high resolution
video onto a low resolution display:

    video-compare -w 1280x720 video1.mp4 video2.mp4

Size the window to fit the usable display bounds while maintaining the video’s aspect ratio. This option adjusts
for elements like taskbars or OS menus. Ideal for maximizing the viewing area while keeping the video dimensions
proportional to the screen:

    video-compare -W video1.mp4 video2.mp4

Automatic in-buffer loop playback, triggered when the buffer fills or end-of-file is reached, streamlines
video analysis by eliminating the need for manual replay initiation (bidirectional "ping-pong" mode, `pp`, is
also available):

    video-compare -a on video1.mp4 video2.mp4

Shift the presentation time stamps of the right video instead of assuming the videos are aligned. A
positive amount has the effect of delaying the left video while negative values conversely delays the
right video. Useful when videos are slightly out of sync:

    video-compare -t 0.080 video1.mp4 video2.mp4

Display videos stacked vertically at full size without a slider (`hstack` for horizontal stacking is
also supported):

    video-compare -m vstack video1.mp4 video2.mp4

Perform simpler comparison of a video with itself using double underscore (`__`) as a placeholder. This
enables tasks such as comparing the video with a time-shifted version of itself or testing various sets
of filters, without the need to enter the same, potentially long path twice:

    video-compare some/very/long/and/complicated/video/path.mp4 __

Preprocess one or both inputs via a list of FFmpeg video filters specified on the command line
(see [FFmpeg's video filters documentation](https://ffmpeg.org/ffmpeg-filters.html#Video-Filters)).
The Swiss Army knife for cropping/padding (comparing videos with different aspect ratios),
adjusting colors, deinterlacing, denoising, speeding up/slowing down, etc.:

    video-compare -l crop=iw:ih-240 -r format=gray,pad=iw+320:ih:160:0 video1.mp4 video2.mp4

Select a demuxer that cannot be auto-detected (such as VapourSynth):

    video-compare --left-demuxer vapoursynth script.vpy video.mp4

Explicit decoder selection for the right video:

    video-compare --right-decoder h264_cuvid video1.mp4 video2.mp4

Compare an AV1 video against itself with and without film grain synthesis applied (requires `libdav1d`; `export_side_data=film_grain` disables grain synthesis during decoding):

    video-compare --right-decoder libdav1d:export_side_data=film_grain input_av1.mkv __

Set the same hardware acceleration type for both videos:

    video-compare --hwaccel cuda video1.mp4 video2.mp4

Set the hardware acceleration type for the left video only:

    video-compare --left-hwaccel videotoolbox video1.mp4 video2.mp4

Apply common filters to both videos and extend them with additional side-specific filters using the
placeholder resolution functionality. This structure also works for demuxer, decoder, and hardware
acceleration settings:

    video-compare -i yadif,hqdn3d -l setfield=bff,__ -r __,scale=iw/2:ih/2 video1.mp4 video2.mp4

Compare a reference (left) video against multiple renditions (right) by specifying more than two input paths.
Useful for comparing a reference encode to multiple renditions (e.g. different bitrates or encoder settings),
or for comparing ground truth, input, and model output in one session. Command-line settings are shared for all
right videos, and the active right video can be switched within the UI:

    video-compare reference.mp4 rendition1.mp4 rendition2.mp4

Override any command-line option for individual right videos using the `::` separator. Global settings
apply to all right videos by default, but can be overridden per-video:

    video-compare -r yadif input.mp4 output1.mp4 \
        output2.mp4::filters=__,scale=1920:-1 \
        output3.mp4::filters=::hwaccel=videotoolbox

The above features can be combined in any order, of course. Launch `video-compare` without any arguments to
see all supported options.

## HDR playback

Without `--hdr`, HDR video is tone-mapped for an sRGB display. The default initial peak
for HDR inputs is 500 nits. Use `-L` or `-R` to set a starting peak for the left or
right input. The peak can still be updated from MaxCLL metadata:

    video-compare -R 850 sdr_video.mp4 hdr_video.mp4

Use `-T rel` to compare HDR and SDR on an SDR display while preserving their relative
brightness relationship as an approximation:

    video-compare -T rel -L 500 hdr_video.mp4 sdr_video.mp4

Use `--hdr` to compare two BT.2020 PQ (HDR10) videos on an HDR display without SDR tone mapping:

    video-compare --hdr left_hdr10.mkv right_hdr10.mkv

The same option works with two BT.2020 HLG videos. HLG uses a 1,000-nit reference peak:

    video-compare --hdr left_hlg.mkv right_hlg.mkv

Native HDR is a work in progress. It requires an HDR-capable display and the Metal renderer
on macOS or the Direct3D 11 renderer on Windows. The option enables 10-bit processing and
sets `-T off` by default. BT.601/BT.709 SDR, BT.2020 PQ, and BT.2020 HLG can be mixed.
Each input is converted to the same linear-light display space. HLG assumes a 1,000-nit
reference display. SDR uses the BT.1886 ideal-black reference (gamma 2.4), with 100-nit
white unless `--sdr-white-nits` is set. This is a content reference, not a display setting.
Native HDR output still needs testing on real hardware. See [HDR status](docs/HDR_STATUS.md) for current limitations.

After the input details, `[OUTPUT] Native HDR active` confirms HDR output. If the window
loses HDR output, the console and video window warn that highlights may clip. The console
also reports when HDR returns. In both SDR and HDR modes, `-v` or `--verbose` reports
whether native HDR is active. With `--hdr`, it also shows headroom relative to SDR white,
white point and scaling details.

In native HDR mode, overlay text defaults to twice its original luminance. Use
`--hdr-text-boost 1` for the original brightness or try `--hdr-text-boost 1.5`
for a smaller increase. The multiplier leaves video and overlay backgrounds unchanged.

Compare a 203-nit SDR reference against HDR, without tone mapping:

    video-compare --hdr --sdr-white-nits 203 sdr_bt709.mkv hdr10.mkv

Ordinary untagged YUV video defaults to BT.709 and limited range, with a warning.
Tagged 625-line PAL (BT.470BG primaries) and 525-line NTSC (SMPTE 170M primaries)
use their own gamuts. A BT.601 matrix with missing primaries is ambiguous: supply
the source primaries explicitly. Ambiguous wide-gamut input likewise needs explicit tags.
Untagged JPEG stills instead use sRGB and full-range JPEG YCbCr. In native HDR,
embedded JPEG ICC profiles are ignored with a warning, so colors may differ for
non-sRGB profiles. Known color tags and explicit overrides take precedence. For a
still that should repeat during playback:

    video-compare --hdr --left-demuxer image2:loop=1 still.jpg hdr10.mkv

In native HDR, press `0` (or start with `-S`) to show absolute linear-light differences on
the right. Press `Y` to cycle through fixed gain (100 nits maps to white), adaptive linear,
adaptive square root, and signed differences (equal pixels are neutral gray). Adaptive
modes set the scale from the sampled 99th percentile of whole-frame differences. Press
`U` to compare luminance only.

In native HDR, `F` saves the two source frames as tagged 16-bit PNGs and the composited view,
including visible overlays, as a 16-bit BT.2020 PQ `_osd_` PNG. The screenshot represents the app's
output before OS or monitor tone mapping. `Shift+F` exports a selected area as two individually
tagged cutouts and a side-by-side PNG without overlays. If their color tags differ, the combined PNG
uses BT.2020 PQ and the same SDR reference white as playback. Matching inputs are joined without
conversion. Export requires an FFmpeg PNG encoder that can write the color tags.

In native HDR, **F1** toggles a side-by-side **luminance histogram** (percent of pixels per PQ-code bin, 0–10,000 nits), **F2** toggles a **BT.2020 Cb/Cr signal vectorscope**, and **F3** toggles the matching **luminance waveform**. F1/F2/F3 share one lazy asynchronous worker with an output mask; closed scopes cause no computation. Legacy FFmpeg scope color modes remain unavailable in `--hdr`.

F2 plots native PQ and HLG directly from full-range nonlinear RGB48 using BT.2100 Table 6. Gold markers are the BT.2111-2 (2020) main bars: **HLG 75% (narrow)** or **PQ 58% (full)**, according to the plotted transfer. Supported BT.709, sRGB, and tagged BT.601 SDR use their own transfer and gamut, then plot as **derived BT.2020 PQ** at the configured `--sdr-white-nits`. Unsupported color metadata makes only that pane unavailable. Equal signal coordinates do not imply equal displayed colors across mixed PQ/HLG panes.

## Configuration file

To keep your preferred settings across launches, create a `video-compare.opt` file in the directory
from which you run `video-compare`. The file is loaded automatically and can contain the same
options you would normally pass on the command line. For example, to reverse the mouse wheel
zoom direction, add:

```text
--wheel-sensitivity -1
```

You can specify multiple options in the file. For a configuration stored elsewhere, use
`--options-file path/to/settings.opt`.

## Controls

If any input is non-seekable (for example, a pipe), you can still pause, browse buffered frames
with `A` and `D`, and advance with `Shift+D`. Seeking, interactive time shifts and cropping require
all inputs to be seekable, including videos currently hidden by `Tab`.

### Basic

- `H`: Toggle on-screen help text for controls
- `V`: Toggle video info overlay
- `Space`: Toggle play/pause
- `,`: Toggle bidirectional in-buffer loop/pause
- `.`: Toggle forward-only in-buffer loop/pause
- `Escape`: Quit
- `Left arrow`: Seek 1 second backward
- `Right arrow`: Seek 1 second forward
- `Up arrow`: Seek 15 seconds forward
- `Down arrow`: Seek 15 seconds backward
- `Page up`: Seek 600 seconds forward
- `Page down`: Seek 600 seconds backward
- `Z`: Magnify area around cursor (shown in lower-left corner)
- `C`: Magnify area around cursor (shown in lower-right corner)
- `J`: Reduce playback speed
- `L`: Increase playback speed
- `A`: Move to the previous frame in the buffer
- `D`: Move to the next frame in the buffer
- `E`: Re-center view around mouse position
- `R`: Global re-center and reset zoom to 100% (x1)
- `S`: Swap left and right video
- `Tab`: Cycle through right videos
- `1`: Toggle hide/show left video
- `2`: Toggle hide/show right video
- `3`: Toggle hide/show HUD
- `4..9`: Viewport zoom 25–800%
- `0`: Toggle video/subtraction mode
- `+`: Time-shift right video 1 frame forward
- `-`: Time-shift right video 1 frame backward

### Advanced

- `P`: Print mouse position and pixel value under cursor to console
- `M`: Print image similarity metrics to console
- `F`: Save both frames and the on-screen content as PNG images
- `I`: Toggle fast/high-quality resizing for input alignment
- `T`: Toggle nearest-neighbor/bilinear video texture filtering
- `Y`: Cycle through subtraction modes
- `U`: Toggle luminance-only subtraction mode
- `W`: Fit and center window to current video view
- `X`: Show the current video frame and UI update rates (FPS)
- `F1`: Toggle Histogram window
- `F2`: Toggle Vectorscope window
- `F3`: Toggle Waveform window
- `Alt+Enter`: Toggle fullscreen
- `Shift+L`: Crop left video interactively
- `Ctrl+L`: Clear crop on left video
- `Ctrl+Shift+L`: Copy left crop to all right videos
- `Shift+R`: Crop right video interactively
- `Ctrl+R`: Clear crop on right video
- `Ctrl+Shift+R`: Copy right crop to left
- `Shift+B`: Crop both videos to the same area
- `Backspace`: Undo last crop operation
- `Shift+D`: Decode and advance one frame
- `Shift+A`: Seek to the previous frame (best with intra-frame formats)
- `Ctrl+Shift+D`: Seek to the next keyframe
- `Ctrl+Shift+A`: Seek to the previous keyframe
- `Shift+M`: Cycle display mode
- `Shift+S`: Cycle aspect view mode
- `Shift+F`: Select a region and save cutouts as PNGs
- `Shift+4..9`: Physical pixel scale 25–800%
- `Shift+X`: Print display state to console
- `Shift+W`: Restore saved window size
- `Ctrl+W`: Restore startup window size
- `Ctrl+Shift+W`: Save current window size
- `Ctrl+Shift+1..0`: Switch directly to right video 1–10
- `Ctrl+C` / `Cmd+C`: Copy the current timestamp of the left video to the clipboard
- `Ctrl+V` / `Cmd+V`: Paste a timestamp from the clipboard and seek to that position
- `Ctrl` + `+/-`: Time-shift right video by 10 frames
- `Alt` + `+/-`: Time-shift right video by 100 frames

### Mouse Controls

Move the mouse horizontally to adjust the movable slider position.

Use the mouse wheel to zoom in/out on the pixel under the cursor. Pan the view by moving the mouse while holding down the right button.

Left-click the mouse to perform a time seek based on the horizontal position of the mouse cursor relative to the window width (the target position is shown in the lower right corner).

### Other

Hold `Ctrl` or `Shift` for smaller relative seek, playback-speed, and zoom adjustments where available.
Availability may depend on conflicts with application shortcuts or operating system bindings.

## Build

### Requirements

Requires FFmpeg development libraries, SDL3, and its TrueType font add-on SDL3_ttf.

On Debian GNU/Linux where SDL3 is packaged, install the development packages via `apt`:

```sh
apt install build-essential libavformat-dev libavcodec-dev libavfilter-dev libavutil-dev libswscale-dev libswresample-dev libsdl3-dev libsdl3-ttf-dev
```

On Fedora Linux the required development packages can be installed via `dnf`:

```sh
dnf install make gcc-c++ ffmpeg-devel SDL3-devel SDL3_ttf-devel
```

If your distribution does not package SDL3, use the [pinned build script](scripts/build_sdl3_prefix.sh) and pass its install path as `SDL3_PREFIX` to `make`.

### Instructions

Compile the source code via GNU Make:

```sh
make
```

The linked `video-compare` executable will be created in the repository root. To perform a system wide installation:

```sh
make install
```

Note that root privileges are required to perform this operation in most environments (hint: use e.g. `sudo`).

## Notes

1. Audio playback is not supported.
2. Keep time-shifts below a few seconds for the best experience.
3. Seeks require re-synchronization on the closest keyframe (i.e., I-frame).

## Practical tips

### Send To Integration in Windows File Explorer

You can launch `video-compare` directly from Windows File Explorer when you only need to specify input files. Simply use:

**Right click → Send to → video-compare**

#### How it works

https://user-images.githubusercontent.com/8549626/166630445-c8c511b7-005f-48aa-83bc-0eb9676cfa2a.mp4

For quick access, select two files, right-click either one, then press:

- **N** to focus _Send to_
- **V** to select _video-compare_

#### Setup

To make _video-compare_ appear in the **Send to** menu:

1. Open the Run dialog (**Windows + R**)
2. Type `shell:sendto` and press Enter
3. Create a shortcut to `video-compare.exe` in this folder

Thanks to [couleurm](https://github.com/couleurm) for sharing this tip and providing the screen recording.

## Contributing

We're always looking for ways to improve and expand the tool. Your feedback and contributions are appreciated.

## Credits

`video-compare` was created by Jon Frydensbjerg (email: jon@pixop.com). The code is mainly based on
the excellent video player GitHub project: https://github.com/pockethook/player

Many thanks to the [FFmpeg](https://github.com/FFmpeg/FFmpeg), [SDL](https://github.com/libsdl-org/SDL) and
[stb](https://github.com/nothings/stb) authors.

## License

`video-compare` is licensed under the [GNU General Public License version 2](LICENSE.md).
Third-party software and the corresponding license texts are listed in
[licenses/THIRD-PARTY-NOTICES.txt](licenses/THIRD-PARTY-NOTICES.txt).

Binary redistributions of `video-compare`, including installers, application bundles, and GUI
frontends that package the executable, must include `LICENSE.md` and the applicable third-party
notices and license texts. The simplest approach is to preserve the complete `licenses/` directory
unchanged.

Source code for each official release is available from the corresponding GitHub release and
repository tag. Redistributors of binary builds must also provide access to the complete
corresponding source code as required by GPLv2.
