"""Independent reference conversion and playback for HDR metric tests."""
import os
from pathlib import Path
import subprocess

import numpy as np

from check_metrics_exports import jobs


def hdr_color_args(trc):
    # FFmpeg 9 also needs the tags on the frames fed to the encoder.
    transfer = {"hlg": "arib-std-b67", "pq": "smpte2084"}[trc]
    return ["-vf", f"setparams=color_primaries=bt2020:color_trc={transfer}",
            "-color_range", "pc", "-colorspace", "rgb", "-color_primaries", "bt2020", "-color_trc", transfer]


def pq(rgb, peak):
    # Independent inverse HLG OETF and luminance-dependent OOTF.
    v = rgb.astype(np.float64) / 65535
    a = .17883277
    b = 1 - 4 * a
    c = 1 - a * np.log(12 - b)
    scene = np.where(v <= .5, v*v/3, (np.exp((v-c)/a) + b)/12)
    luma = scene @ np.array([.2627, .6780, .0593])
    gamma = float(np.float32(1.2 + .42 * np.log10(peak/1000)))
    power = (scene * (peak/10000 * luma ** (gamma-1))[..., None]) ** (2610/16384)
    signal = ((3424/4096 + 2413/128*power) / (1 + 2392/128*power)) ** (2523/32)
    return np.rint(signal * 65535).astype("<u2")


def measure(app, folder, paths, selection, settings, live=False, custom_peak=False):
    env = dict(os.environ, PIXVQA_BIN=str(Path(os.environ["PIXVQA_BIN"]).resolve()),
               PIXVQA_TEST_METRICS=selection,
               PIXVQA_TEST_SETTINGS=settings, PIXVQA_TEST_EXPORT="1")
    for flag, enabled in (("PIXVQA_TEST_LIVE", live), ("PIXVQA_TEST_HLG_600", custom_peak)):
        env.pop(flag, None)
        if enabled:
            env[flag] = "1"
    verifier = env.get("PIXVQA_EXPORT_VERIFIER")
    if verifier:
        verifier = str(Path(verifier).resolve())
        env.update(PIXVQA_REAL_BIN=env["PIXVQA_BIN"], PIXVQA_BIN=verifier, PIXVQA_REPLY_LOG="replies.fipc")
    run = subprocess.run([app, "hdr-perceptual", *paths], cwd=folder, env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=230, text=True)
    if run.returncode:
        print(run.stdout)
        run.check_returncode()
    if verifier:
        subprocess.run([verifier, folder / "replies.fipc", *folder.glob("*.json"), *folder.glob("*.csv")], check=True)
    return jobs(folder)
