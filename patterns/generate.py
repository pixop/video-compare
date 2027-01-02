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
HUES = 4 * FRAMES  # 120 samples per side of the vectorscope hexagon.
PQ_BAR = 593 / 1023  # Same full-range 58% PQ reference as the HDR vectorscope.
R709, R_P3, R2020, RADIUS = 74, 111, 140, 148
SDR_FILTER = "format=rgb48,zscale=p=bt709:t=iec61966-2-1:npl=500"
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


def neutral_frame(light, transfer, full_chroma=False):
    # Raw planar limited-range 10-bit Y' followed by Cb and Cr.
    planes = np.full((H * 3 if full_chroma else H * 3 // 2, W), 512, dtype="<u2")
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


def pq_nits(pq):
    p = pq ** (32 / 2523)
    return 10000 * (np.maximum(p - 3424 / 4096, 0) / (2413 / 128 - 2392 / 128 * p)) ** (16384 / 2610)


def pq_yuv(pq):
    y = pq @ Y2020
    cb = (pq[..., 2] - y) / (1 - Y2020[2])
    cr = (pq[..., 0] - y) / (1 - Y2020[0])
    return np.stack([64 + 876 * y, 512 + 448 * cb, 512 + 448 * cr], axis=-1)


def convert_colors(yuv, sdr):
    # Batch the candidate colors into a single raw frame. The final row may
    # need padding when retrying just the colors that failed to match.
    pixels = yuv.reshape(-1, 3)
    padded = np.pad(pixels, ((0, -len(pixels) % HUES), (0, 0)), mode="edge")
    planes = np.moveaxis(padded.reshape(-1, HUES, 3), -1, 0).astype("<u2")
    cmd = ["ffmpeg", "-v", "error", "-f", "rawvideo", "-pixel_format", "yuv444p10le",
           "-video_size", f"{HUES}x{planes.shape[1]}", "-color_range", "tv", "-colorspace", "bt2020nc",
           "-color_primaries", "bt2020", "-color_trc", "smpte2084", "-i", "pipe:0",
           "-vf", SDR_FILTER if sdr else "format=rgb48", "-pix_fmt", "rgb24" if sdr else "rgb48le",
           "-f", "rawvideo", "-"]
    output = subprocess.check_output(cmd, input=planes.tobytes())
    rgb = np.frombuffer(output, np.uint8 if sdr else "<u2").reshape(-1, 3)
    return rgb[:len(pixels)].reshape(yuv.shape)


def scope_bins(yuv):
    # Map limited-range chroma to the vectorscope's signed 257 x 257 grid.
    return np.rint((yuv[..., 1:] - 512) * (256 / 896))


def match_colors(wide, rim=False):
    # Clip only the negative linear BT.709 channels, then store both colors
    # in BT.2020 PQ. Independent rounding can leave visible seams in SDR.
    to_709 = np.linalg.solve(BT709, BT2020)
    narrow = np.maximum(pq_nits(wide) @ to_709.T, 0) @ np.linalg.inv(to_709).T
    targets = pq_yuv(np.stack([signal(narrow, "pq"), wide]))
    palette = np.zeros_like(targets, dtype="<u2")
    pending = np.arange(len(wide))
    for radius in (2, 4):
        # Search a larger neighborhood only for the few remaining colors.
        axis = np.arange(-radius, radius + 1)
        offsets = np.stack(np.meshgrid(axis, axis, axis, indexing="ij"), axis=-1).reshape(-1, 3)
        goal = targets[:, pending, None, :]
        candidates = np.rint(goal) + offsets
        error = np.sum((candidates - goal) ** 2, axis=-1)
        if rim:
            # Keep every sample on its intended hexagon bin after RGB48 conversion.
            decoded = convert_colors(candidates[1], sdr=False) / 65535
            off_target = scope_bins(pq_yuv(decoded)) != scope_bins(goal[1])
            error[1, off_target.any(axis=-1)] = np.inf

        # Pack each 8-bit RGB triplet into one integer for the pairwise comparison.
        left, right = convert_colors(candidates, sdr=True).astype(int) @ [65536, 256, 1]
        for i, index in enumerate(pending):
            a, b = np.nonzero(left[i, :, None] == right[i, None, :])
            if not a.size:
                continue
            scores = error[0, i, a] + error[1, i, b]
            best = np.argmin(scores)
            if np.isfinite(scores[best]):
                palette[0, index] = candidates[0, i, a[best]]
                palette[1, index] = candidates[1, i, b[best]]
        pending = np.flatnonzero(palette[0, :, 0] == 0)  # Legal Y′ starts at 64.
        if not pending.size:
            return palette
    raise ValueError(f"No matching SDR pair for {pending.size} gamut samples")


@lru_cache(maxsize=1)
def gamut_palette():
    # Interpolate hue in PQ so even the darkest increments near a primary
    # advance by at most one vectorscope bin. Use the same hues in each gamut.
    vertices = PQ_BAR * np.array([[1, 0, 0], [1, 1, 0], [0, 1, 0], [0, 1, 1], [0, 0, 1], [1, 0, 1]])
    rim = np.linspace(vertices, np.roll(vertices, -1, axis=0), HUES // 6,
                      endpoint=False, axis=1).reshape(HUES, 3)
    bins = scope_bins(pq_yuv(rim))
    if np.any(np.abs(bins - np.roll(bins, 1, axis=0)) > 1):
        raise ValueError("Too few hues for a connected vectorscope outline")
    linear = pq_nits(rim)
    inner = linear @ np.linalg.solve(BT2020, BT709).T
    # A small part of P3 red lies outside BT.2020.
    p3 = np.maximum(linear @ np.linalg.solve(BT2020, P3).T, 0)
    # Half-pixel radial steps. Hold the final eight pixels at full saturation
    # so every hue is sampled even where the circle crosses the pixel grid.
    rings = np.concatenate([
        np.linspace(signal(inner, "pq"), signal(p3, "pq"), 2 * (R_P3 - R709), endpoint=False),
        np.linspace(signal(p3, "pq"), rim, 2 * (R2020 - R_P3), endpoint=False),
    ])
    palette = np.empty((2, len(rings) + 1, HUES, 3), dtype="<u2")
    # Limit temporary storage for the candidate search.
    for start in range(0, len(rings), 4):
        batch = rings[start:start + 4]
        matched = match_colors(batch.reshape(-1, 3))
        palette[:, start:start + len(batch)] = matched.reshape(2, len(batch), HUES, 3)
    palette[:, -1] = match_colors(rim, rim=True)
    if np.any(np.all(palette[0, -1] == palette[1, -1], axis=1)):
        raise ValueError("Gamut rims must remain distinct in PQ")
    return inner, palette


def wheel(wide):
    labels = []
    patches = []
    for side, names in enumerate((("RED", "GREEN", "BLUE"), ("CYAN", "MAGENTA", "YELLOW"))):
        for row, name in enumerate(names):
            x, y = 32 + 752 * side, 88 + 128 * row
            labels.append((x + 72, y + 100, name))
            patches.append((x, y, (side * 3 + row * 2) % 6))
    frame = neutral_frame(label_layer("GAMUT", "BT.2020 PQ", labels), "pq", full_chroma=True)
    planes = frame.reshape(3, H, W)
    narrow, palettes = gamut_palette()
    palette = palettes[int(wide)]
    for x, y, index in patches:
        planes[:, y:y + 80, x:x + 144] = palette[-1, index * HUES // 6, :, None, None]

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
    region = planes[:, 72:456, 288:672]
    region[0] = np.rint(64 + 876 * signal(dial, "pq"))

    # Both wheels share a gradient from gray to the BT.709 boundary.
    inner = distance <= R709
    outer = (distance > R709) & (distance <= RADIUS)
    level = np.rint(2 * (np.minimum(distance[outer], R2020) - R709)).astype(int)
    saturation = distance[inner, None] / R709
    hue = np.rint(phase * HUES / FRAMES).astype(int)
    rim = (distance >= R2020) & (distance <= RADIUS)
    if np.unique(hue[rim] % HUES).size != HUES:
        raise ValueError("The rim does not contain every hue")
    for i in range(FRAMES):
        index = (hue - i * (HUES // FRAMES)) % HUES
        gradient = 40 + saturation * (narrow[index[inner]] - 40)
        region[:, inner] = np.rint(pq_yuv(signal(gradient, "pq"))).T
        region[:, outer] = palette[level, index[outer]].T
        angle = 2 * np.pi * i / FRAMES
        dot = np.hypot(x - 183 * np.sin(angle), y + 183 * np.cos(angle))
        region[0, distance > 176] = round(64 + 876 * signal(DARK, "pq"))
        region[0, dot < 4.5] = round(64 + 876 * signal(100, "pq"))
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


def encode(path, transfer, frames, pixel_format):
    gamut = pixel_format == "yuv444p10le"
    tags = color_tags(transfer)
    params = f"keyint={FPS}:min-keyint={FPS}:scenecut=0:open-gop=0:lossless=1:"
    if not gamut:
        params += "chromaloc=1:"
    params += "info=0:log-level=error:pools=4"
    cmd = ["ffmpeg", "-v", "error", "-f", "rawvideo", "-pixel_format", pixel_format,
           "-video_size", f"{W}x{H}", "-framerate", str(FPS), "-i", "pipe:0",
           "-c:v", "libx265", "-profile:v", "main444-10" if gamut else "main10", "-preset", "veryslow" if gamut else "slow",
           "-x265-params", params, "-color_range", "tv", "-colorspace", tags["color_space"],
           "-color_primaries", tags["color_primaries"], "-color_trc", tags["color_transfer"],
           "-fflags", "+bitexact"]
    if not gamut:
        cmd.extend(["-chroma_sample_location", "center"])
    cmd.append(str(path))
    digest = hashlib.sha256()
    with subprocess.Popen(cmd, stdin=subprocess.PIPE) as encoder:
        for index, frame in enumerate(frames):
            annotate(frame, index, transfer)
            digest.update(frame)
            encoder.stdin.write(frame)
    if encoder.returncode:
        raise subprocess.CalledProcessError(encoder.returncode, cmd)
    return digest.hexdigest()


def verify(path, transfer, pixel_format, expected_hash):
    gamut = pixel_format == "yuv444p10le"
    target = dict(codec_name="hevc", profile="Rext" if gamut else "Main 10", width=W, height=H, pix_fmt=pixel_format,
                  avg_frame_rate=f"{FPS}/1", color_range="tv", **color_tags(transfer))
    if not gamut:
        target["chroma_location"] = "center"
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
                                      "-pix_fmt", pixel_format, "-f", "hash", "-hash", "sha256", "-"], text=True)
    if actual.strip() != "SHA256=" + expected_hash:
        raise ValueError(f"{path.name} decoded pixels differ from the generated samples")
    print(f"{path.name}  {path.stat().st_size / 1024:.1f} KiB  OK", flush=True)


def sdr_digest(path):
    return subprocess.check_output(["ffmpeg", "-v", "error", "-i", str(path), "-vf", SDR_FILTER,
                                    "-fps_mode", "passthrough", "-pix_fmt", "rgb24", "-f", "hash", "-"])


def main():
    clips = [(f"luminance-{t}.mkv", t, staircase(t)) for t in TRANSFERS]
    clips += [("gamut-709.mkv", "pq", wheel(False)), ("gamut-2020.mkv", "pq", wheel(True))]
    with TemporaryDirectory(dir=HERE) as tmp:
        for name, transfer, frames in clips:
            path = Path(tmp) / name
            pixel_format = "yuv444p10le" if name.startswith("gamut-") else "yuv420p10le"
            digest = encode(path, transfer, frames, pixel_format)
            verify(path, transfer, pixel_format, digest)
        if sdr_digest(Path(tmp) / "gamut-709.mkv") != sdr_digest(Path(tmp) / "gamut-2020.mkv"):
            raise ValueError("Gamut clips differ after default 8-bit SDR conversion")
        for name, _, _ in clips:
            (Path(tmp) / name).replace(HERE / name)


if __name__ == "__main__":
    main()
