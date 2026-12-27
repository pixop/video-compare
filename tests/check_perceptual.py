"""Exercise ColorVideoVDP through M, Ctrl+M and Alt+M on lossless RGB fixtures."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np
import pycvvdp
import torch

from check_metrics_exports import jobs


def video(path, trc, distorted):
    # Non-neutral colors and moving distortion, with the largest change
    # after the six-pair buffer. Preserve every RGB code in the fixture.
    t, y, x = np.indices((18, 108, 192))
    ramp = (2 * x + 3 * y + 9 * t) % 310
    rgb = np.stack((ramp * 142, (x * 173 + t * 811) % 40000, (330 - ramp) * 145), -1) + 5800
    if distorted:
        rgb = rgb // (460 + 550 * (t % 4))[..., None] * (460 + 550 * (t % 4))[..., None]
        rgb[(t == 3) & (x < 32)] = 15000
        rgb[(t == 8) & (x > 12)] = 36000
    rgb = rgb.astype("<u2")
    subprocess.run(["ffmpeg", "-v", "error", "-f", "rawvideo", "-pixel_format", "rgb48le",
                    "-video_size", "192x108", "-framerate", "30", "-i", "-", "-pix_fmt", "gbrp16le",
                    "-color_range", "pc", "-colorspace", "rgb", "-color_primaries", "bt2020",
                    "-color_trc", "arib-std-b67" if trc == "hlg" else "smpte2084",
                    "-c:v", "ffv1", "-threads", "2", "-level", "3", path], input=rgb.tobytes(), check=True)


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


def predict(ref, test, display, device, fps):
    # One call on the entire video, independent of the worker's rolling filter.
    m = pycvvdp.cvvdp(display_name=display, device=torch.device(device), temp_padding="replicate", quiet=True)
    with torch.no_grad():
        score, stats = m.predict(test, ref, dim_order="FHWC", frames_per_second=fps)
        if len(test) == 1:
            return score.item(), [score.item()]
        features = torch.tensor(stats["Q_per_ch"], device=m.device)
        weights = m.get_ch_weights(features.shape[1])
        channels = features * weights
        channels[:, :, :, -1] *= m.baseband_weight[:features.shape[1]][None, :, None]
        bands = m.lp_norm(channels, m.beta_sch, dim=3, normalize=False)
        distortion = m.lp_norm(bands, m.beta_tch, dim=1, normalize=False)
        return score.item(), m.met2jod(distortion.flatten()).tolist()


def check(app, root, pair, device, *, live=False, chip=False, force_pq=False, custom_peak=False, vmaf=None):
    suffix = "-live" if live else "-rendered" if force_pq else "-600" if custom_peak else ""
    folder = root / ("-".join(pair) + suffix)
    folder.mkdir()
    display = "standard_hdr_hlg" if pair == ("hlg", "hlg") and not (force_pq or custom_peak) else "standard_hdr_pq"
    fps = 60 if vmaf == "uhd" else 30
    settings = f"device={device}:duration={(12 if live else 6)/fps}"
    if vmaf:
        paths = [root / f"metrics_{side}_{trc}.mkv" for side, trc in zip(("ref", "test"), pair)]
        settings += ":preload=on:vmaf-distance=" + ("3h" if vmaf == "uhd" else "5h")
        selection = "cvvdp,vmaf"
    else:
        paths = [folder / "reference.mkv", folder / "test.mkv"]
        for i, (path, trc) in enumerate(zip(paths, pair)):
            video(path, trc, bool(i))
        selection = "cvvdp,pu21-psnr"
    if chip and not vmaf and pair == ("hlg", "hlg"):
        settings += ":preload=on"
    if force_pq:
        settings += ":cvvdp-display=standard_hdr_pq"
    env = dict(os.environ, PIXVQA_BIN=str(Path(os.environ["PIXVQA_BIN"]).resolve()),
               PIXVQA_TEST_METRICS=selection + (",hdr-chipqa" if chip else ""),
               PIXVQA_TEST_SETTINGS=settings, PIXVQA_TEST_EXPORT="1")
    for flag, enabled in (("PIXVQA_TEST_LIVE", live), ("PIXVQA_TEST_HLG_600", custom_peak)):
        env.pop(flag, None)
        if enabled:
            env[flag] = "1"
    verifier = env.get("PIXVQA_EXPORT_VERIFIER")
    if verifier:
        verifier = str(Path(verifier).resolve())
        env.update(PIXVQA_REAL_BIN=env["PIXVQA_BIN"], PIXVQA_BIN=verifier, PIXVQA_REPLY_LOG="replies.fipc")
    if device == "cuda":
        torch.cuda.empty_cache()  # Release the previous reference run's cached allocations.
    run = subprocess.run([app, "hdr-perceptual", *paths], cwd=folder, env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=230, text=True)
    if run.returncode:
        print(run.stdout)
        run.check_returncode()
    if verifier:
        subprocess.run([verifier, folder / "replies.fipc", *folder.glob("*.json"), *folder.glob("*.csv")], check=True)
    frame, buffer, capture = jobs(folder)
    # Decode the lossless sources independently of video-compare. The full
    # prediction can run after the player releases its GPU memory.
    prepared = []
    width = {"hd": 1920, "uhd": 3840, None: 192}[vmaf]
    for path, trc, peak in zip(paths, pair, (600 if custom_peak else 1000, 1000)):
        raw = subprocess.check_output(["ffmpeg", "-v", "error", "-threads", "4", "-i", path, "-pix_fmt", "rgb48le",
                                       "-threads", "4", "-f", "rawvideo", "pipe:1"])
        frames = np.frombuffer(raw, dtype="<u2").reshape(6 if vmaf else 18, -1, width, 3)
        prepared.append(pq(frames, peak) if trc == "hlg" and display == "standard_hdr_pq" else frames)
    for result, mode, n in [(frame, "frame", 1), (buffer, "buffer", 6), (capture, "capture", 12 if live else 6)]:
        job = result["job"]
        assert job["mode"] == mode and job["pairs"] == n, job
        assert [f["pts_us"] for f in result["timeline"]] == [round(i * 1000/fps)*1000 for i in range(n)]
        model = result["models"]["cvvdp"]
        assert model["display"] == display and model["device"] == device and len(model["revision"]) == 40
        if vmaf:
            assert model["warm"]
            variant = "hfr_3d0h_2160" if vmaf == "uhd" else "5d0h"
            assert result["models"]["vmaf"]["id"] == "hdr_vmaf_v1.1.8_" + variant
            assert next(s for s in result["summaries"] if s["metric"] == "vmaf")["status"] == "ok"
        assert model["hlg_to_pq_ref"] == (pair[0] == "hlg" and display == "standard_hdr_pq")
        assert model["hlg_to_pq_dist"] == (pair[1] == "hlg" and display == "standard_hdr_pq")
        summary, = [s for s in result["summaries"] if s["metric"] == "cvvdp"]
        assert summary["device"] == device and summary["effective_transfer"] == display.split("_")[-1]
        scores = [s["value"] for s in result["samples"] if s["metric"] == "cvvdp"]
        jod, expected = predict(prepared[0][:n], prepared[1][:n], display, device, fps)
        np.testing.assert_allclose(scores + [summary["value"]], expected + [jod], atol=1e-4, rtol=0)
        if n > 1:
            assert summary["kind"] == "jod-equivalent" and summary["pooling"] == "cvvdp-jod"
            assert summary["qcs_lower"] == 2 and summary["qcs_upper"] == 10
            assert summary["worst_index"] == np.argmin(expected)
            assert abs(summary["qcs"] - 100*np.clip((np.array(expected)-2)/8, 0, 1).mean()) < .001
            if chip:
                assert result["models"]["hdr-chipqa"]["warm"] == (mode == "capture" or "preload=on" in settings)
                sides = {s["side"]: s for s in result["summaries"] if s["metric"] == "hdr-chipqa"}
                assert set(sides) == {"left", "right"}
                for side, trc in zip(("left", "right"), pair):
                    s = sides[side]
                    assert s["status"] == "ok" and s["device"] == "cpu" and s["effective_transfer"] == trc
                    assert s["qcs_status"] == "not-applicable" and s["kind"] == "pooled-only"
        print(f"PASS {device} {folder.name} {mode} {n} pairs, {jod:.6f} JOD", flush=True)
    if not live:
        for field in ("summaries", "samples", "timeline"):
            assert buffer[field] == capture[field], field


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--device", choices=["cpu", "cuda"], default="cpu")
    parser.add_argument("--chipqa", action="store_true")
    parser.add_argument("--vmaf", choices=["hd", "uhd"], help="use 1080p30 or 2160p60 fixtures and the alternate VMAF models")
    args = parser.parse_args()
    torch.set_num_threads(4)
    with tempfile.TemporaryDirectory() as temp:
        if args.vmaf:
            if args.vmaf == "uhd":
                os.environ["PIXVQA_TEST_VMAF_UHD"] = "1"
            else:
                os.environ.pop("PIXVQA_TEST_VMAF_UHD", None)
            subprocess.run([Path(__file__).with_name("generate_integration_media.sh"), temp, "--vmaf"], check=True)
            for trc in ("hlg", "pq"):
                check(args.app.resolve(), Path(temp), (trc, trc), args.device, chip=args.chipqa, vmaf=args.vmaf)
            return
        for trc in ("hlg", "pq"):
            check(args.app.resolve(), Path(temp), (trc, trc), args.device, chip=args.chipqa)
            check(args.app.resolve(), Path(temp), (trc, trc), args.device, live=True, chip=args.chipqa)
        for pair in (("hlg", "pq"), ("pq", "hlg")):
            check(args.app.resolve(), Path(temp), pair, args.device)
        check(args.app.resolve(), Path(temp), ("hlg", "hlg"), args.device, force_pq=True)
        check(args.app.resolve(), Path(temp), ("hlg", "hlg"), args.device, custom_peak=True)


if __name__ == "__main__":
    main()
