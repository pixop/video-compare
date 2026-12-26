#!/usr/bin/env python3
"""Generate the five 10-bit video-compare reference clips using FFmpeg and libx265."""

import ast
import hashlib
import io
import json
import subprocess
from functools import lru_cache
from pathlib import Path
from tempfile import TemporaryDirectory

import numpy as np
from PIL import Image, ImageDraw, ImageFont

HERE = Path(__file__).resolve().parent
W, H, FPS, SECONDS = 960, 540, 30, 6
FRAMES = FPS * SECONDS
LEVELS = np.array([0, .01, .1, 1, 10, 50, 100, 203, 400, 1000, 4000, 10000])
TRANSFERS = {"sdr": "bt709", "pq": "smpte2084", "hlg": "arib-std-b67"}
Y2020 = np.array([.2627, .6780, .0593])
PATCH_NITS = 40
DARK = .25


def signal(nits, transfer):
    """Display light to normalized signal. SDR and HLG patterns are neutral."""
    if transfer == "sdr":
        return np.minimum(nits / 100, 1) ** (1 / 2.4)
    if transfer == "hlg":
        # Invert the 1,000-nit reference OOTF for gray, then apply the HLG OETF.
        scene = np.minimum(nits / 1000, 1) ** (1 / 1.2)
        high = .17883277 * np.log(np.maximum(12 * scene - .28466892, 1e-10)) + .55991073
        return np.where(scene <= 1 / 12, np.sqrt(3 * scene), high)
    y = (nits / 10000) ** (2610 / 16384)
    return ((3424 / 4096 + 2413 / 128 * y) / (1 + 2392 / 128 * y)) ** (2523 / 32)


@lru_cache(maxsize=None)
def font(size):
    # Reuse the app's embedded Source Code Pro so no system font is needed.
    header = (HERE.parent / "third_party/source_code_pro_regular_ttf.h").read_text("ascii")
    data = ast.literal_eval("b" + header[header.index('"'):header.rindex('"') + 1])
    return ImageFont.truetype(io.BytesIO(data), size)


def label_layer(title, unit, captions):
    mask = Image.new("L", (W, H))
    draw = ImageDraw.Draw(mask)

    def label(x, y, text, size, anchor="mm", bold=False):
        draw.text((x, y), text, font=font(size), anchor=anchor, fill=255, stroke_width=int(bold))

    label(30, 42, title, 26, "lm", True)
    label(W - 30, 42, unit, 22, "rm")
    for x, y, text in captions:
        label(x, y, text, 19)
    for i in range(SECONDS):
        label(105 + i * 150, 500, f"{i} s", 17)
    return DARK + (80 - DARK) * (np.asarray(mask) / 255) ** 2


def neutral_frame(light, transfer):
    # Raw planar limited-range 10-bit 4:2:0, Y' followed by Cb and Cr.
    planes = np.full((H * 3 // 2, W), 512, dtype="<u2")
    planes[:H] = np.rint(64 + 876 * signal(light, transfer))
    return planes


def staircase(transfer):
    labels = [(67 + 75 * i, 95, f"{level:g}") for i, level in enumerate(LEVELS)]
    light = label_layer("LUMINANCE", "Target (nits)", labels)
    light[120:264, 30:930] = np.repeat(LEVELS, 75)
    # Continuous log ramp from 0.01 to 10,000 nits, one decade per second.
    light[280:332, 30:930] = np.geomspace(.01, 10000, 900)
    frame = neutral_frame(light, transfer)
    y, x = np.ogrid[334:462, 30:930]
    for i in range(FRAMES):
        # Wrap both sides of the spot so the last-to-first step is seamless.
        dx = (x + .5 - (105 + 900 * i / FRAMES) + 450) % 900 - 450
        distance = np.hypot(dx, y + .5 - 398)
        spot = DARK + (1000 - DARK) * np.exp(-np.maximum(distance - 13, 0) ** 2 / 90)
        frame[334:462, 30:930] = np.rint(64 + 876 * signal(spot, transfer))
        yield frame


def rgb_to_xyz(primaries):
    # xy chromaticities, columns scaled to the same D65 white.
    # https://www.w3.org/TR/css-color-4/#predefined
    def xyz(x, y):
        return np.array([x, y, 1 - x - y]) / y

    basis = np.column_stack([xyz(x, y) for x, y in primaries])
    return basis * np.linalg.solve(basis, xyz(.3127, .3290))


BT709 = rgb_to_xyz([(.64, .33), (.30, .60), (.15, .06)])
P3 = rgb_to_xyz([(.68, .32), (.265, .69), (.15, .06)])
BT2020 = rgb_to_xyz([(.708, .292), (.170, .797), (.131, .046)])


def vertices(gamut):
    # Saturated R, Y, G, C, B, M in linear BT.2020. A sliver of P3 red
    # falls outside BT.2020. Clip before normalizing each vertex to equal Y.
    colors = np.array([[1, 0, 0], [1, 1, 0], [0, 1, 0], [0, 1, 1], [0, 0, 1], [1, 0, 1]])
    rgb = np.maximum(colors @ np.linalg.solve(BT2020, gamut).T, 0)
    return rgb * (PATCH_NITS / (rgb @ Y2020))[:, None]


def write_rgb(frame, x, y, rgb):
    """Convert an even-aligned BT.2020 patch to limited-range PQ Y'CbCr."""
    height, width = rgb.shape[:2]
    pq = signal(rgb, "pq")
    luma = pq @ Y2020
    frame[y:y + height, x:x + width] = np.rint(64 + 876 * luma)
    chroma = frame[H:].reshape(2, H // 2, W // 2)
    for plane, channel in zip(chroma, (2, 0)):
        diff = (pq[..., channel] - luma) / (2 * (1 - Y2020[channel]))
        subsampled = diff.reshape(height // 2, 2, width // 2, 2).mean(axis=(1, 3))
        plane[y // 2:(y + height) // 2, x // 2:(x + width) // 2] = np.rint(512 + 896 * subsampled)


def wheel(wide):
    labels = []
    patches = []
    for side, names in enumerate((("RED", "GREEN", "BLUE"), ("CYAN", "MAGENTA", "YELLOW"))):
        for row, name in enumerate(names):
            x, y = 32 + 752 * side, 88 + 128 * row
            labels.append((x + 72, y + 100, name))
            patches.append((x, y, (side * 3 + row * 2) % 6))
    frame = neutral_frame(label_layer("GAMUT", "Y = 40 nits", labels), "pq")
    narrow = vertices(BT709)
    outer = vertices(BT2020) if wide else narrow
    for x, y, index in patches:
        write_rgb(frame, x, y, np.broadcast_to(outer[index], (80, 144, 3)))

    # One tick per frame. The white dot follows red clockwise from noon.
    y, x = np.mgrid[-192:192, -192:192] + .5
    distance = np.hypot(x, y)
    phase = np.arctan2(x, -y) * FRAMES / (2 * np.pi)
    tick = np.rint(phase)
    second = tick % FPS == 0
    width = np.where(second, 3, 1)
    height = np.where(second, 19, np.where(tick % 5 == 0, 12, 6))
    offset = np.abs(phase - tick) * (2 * np.pi / FRAMES) * distance
    coverage = np.clip((width + 1) / 2 - offset, 0, 1)
    coverage *= (distance > 156) & (distance < 156 + height)
    dial = DARK + coverage * np.where(second, 80, np.where(tick % 5 == 0, 35, 10))
    rgb = np.repeat(dial[..., None], 3, axis=2)

    # Interpolate hue between adjacent equal-Y vertices, then interpolate
    # radially. The two wheels are identical through half the radius.
    rings = np.array([np.full_like(narrow, PATCH_NITS), narrow, vertices(P3) if wide else narrow, outer])
    inside = distance <= 148
    pos = np.interp(distance[inside], [0, 74, 111, 148], [0, 1, 2, 3])
    lo = np.minimum(pos.astype(int), 2)
    mix = (pos - lo)[:, None]
    for i in range(FRAMES):
        hue = ((phase[inside] - i) / FPS) % 6
        sector = hue.astype(int)
        fraction = (hue - sector)[:, None]

        def at(ring):
            a = rings[ring, sector]
            return a + fraction * (rings[ring, (sector + 1) % 6] - a)

        rgb[inside] = (1 - mix) * at(lo) + mix * at(lo + 1)
        angle = 2 * np.pi * i / FRAMES
        dot = np.hypot(x - 183 * np.sin(angle), y + 183 * np.cos(angle))
        rgb[distance > 176] = DARK
        rgb[dot < 4.5] = 100
        write_rgb(frame, 288, 72, rgb)
        yield frame


def annotate(frame, index, transfer):
    for i in range(SECONDS):
        left = 34 + i * 150
        value = 80 if i == index // FPS else 4
        frame[472:476, left:left + 142] = round(64 + 876 * signal(value, transfer))
    counter = Image.new("L", (140, 38))
    ImageDraw.Draw(counter).text((70, 19), f"FRAME {index:03}", font=font(19), anchor="mm", fill=255)
    light = DARK + (60 - DARK) * (np.asarray(counter) / 255) ** 2
    frame[23:61, 410:550] = np.rint(64 + 876 * signal(light, transfer))


def color_tags(transfer):
    primaries, matrix = ("bt709", "bt709") if transfer == "sdr" else ("bt2020", "bt2020nc")
    return dict(color_primaries=primaries, color_transfer=TRANSFERS[transfer], color_space=matrix)


def encode(path, transfer, frames):
    tags = color_tags(transfer)
    params = (f"keyint={FPS}:min-keyint={FPS}:scenecut=0:open-gop=0:lossless=1:"
              "chromaloc=1:info=0:log-level=error:pools=4")
    cmd = ["ffmpeg", "-v", "error", "-f", "rawvideo", "-pixel_format", "yuv420p10le",
           "-video_size", f"{W}x{H}", "-framerate", str(FPS), "-i", "pipe:0",
           "-c:v", "libx265", "-profile:v", "main10", "-preset", "slow", "-x265-params", params,
           "-chroma_sample_location", "center", "-color_range", "tv", "-colorspace", tags["color_space"],
           "-color_primaries", tags["color_primaries"], "-color_trc", tags["color_transfer"],
           "-fflags", "+bitexact", str(path)]
    digest = hashlib.sha256()
    with subprocess.Popen(cmd, stdin=subprocess.PIPE) as encoder:
        for index, frame in enumerate(frames):
            annotate(frame, index, transfer)
            digest.update(frame)
            encoder.stdin.write(frame)
    if encoder.returncode:
        raise subprocess.CalledProcessError(encoder.returncode, cmd)
    return digest.hexdigest()


def verify(path, transfer, expected_hash):
    target = dict(codec_name="hevc", profile="Main 10", width=W, height=H, pix_fmt="yuv420p10le",
                  avg_frame_rate=f"{FPS}/1", color_range="tv", chroma_location="center", **color_tags(transfer))
    fields = "stream=" + ",".join(target) + ":frame=key_frame,best_effort_timestamp_time"
    info = json.loads(subprocess.check_output(["ffprobe", "-v", "error", "-show_entries", fields,
                                               "-of", "json", str(path)]))
    if info["streams"] != [target]:
        raise ValueError(f"{path.name} has unexpected streams or color tags: {info['streams']}")
    if len(info["frames"]) != FRAMES:
        raise ValueError(f"{path.name} must contain {FRAMES} frames")
    for i, frame in enumerate(info["frames"]):
        pts = float(frame["best_effort_timestamp_time"])
        # The Matroska time base rounds each timestamp to a millisecond.
        if abs(pts - i / FPS) > .00051 or bool(frame["key_frame"]) != (i % FPS == 0):
            raise ValueError(f"{path.name} has unexpected timing or keyframe flag at frame {i}")
    actual = subprocess.check_output(["ffmpeg", "-v", "error", "-i", str(path), "-fps_mode", "passthrough",
                                      "-pix_fmt", "yuv420p10le", "-f", "hash", "-hash", "sha256", "-"], text=True)
    if actual.strip() != "SHA256=" + expected_hash:
        raise ValueError(f"{path.name} decoded pixels differ from the generated samples")
    print(f"{path.name}  {path.stat().st_size / 1024:.1f} KiB  OK", flush=True)


def main():
    clips = [(f"luminance-{t}.mkv", t, staircase(t)) for t in TRANSFERS]
    clips += [("gamut-709.mkv", "pq", wheel(False)), ("gamut-2020.mkv", "pq", wheel(True))]
    with TemporaryDirectory(dir=HERE) as tmp:
        for name, transfer, frames in clips:
            path = Path(tmp) / name
            digest = encode(path, transfer, frames)
            verify(path, transfer, digest)
        for name, _, _ in clips:
            (Path(tmp) / name).replace(HERE / name)


if __name__ == "__main__":
    main()
