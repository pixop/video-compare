"""Exercise ColorVideoVDP through M, Ctrl+M and Alt+M on lossless RGB fixtures."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np
import pycvvdp
import torch

from hdr_metrics import hdr_color_args, measure, pq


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
                    *hdr_color_args(trc),
                    "-c:v", "ffv1", "-threads", "2", "-level", "3", path], input=rgb.tobytes(), check=True)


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


def compare_cpu(ref, test, display, fps, scores, summary):
    cpu_jod, cpu_trace = predict(ref, test, display, "cpu", fps)
    # FP32 PQ decoding differs across devices, including when HLG is rendered to PQ.
    limits = (2e-3, 5e-4, 3e-3) if display == "standard_hdr_pq" else (1e-4,) * 3
    assert len(cpu_trace) == len(scores)
    errors = [np.max(np.abs(np.array(scores) - cpu_trace)), abs(summary["value"] - cpu_jod)]
    if len(scores) > 1:
        cpu_qcs = 100 * np.clip((np.array(cpu_trace) - 2) / 8, 0, 1).mean()
        errors.append(abs(summary["qcs"] - cpu_qcs))
    comparison = ""
    for field, error, limit in zip(("trace", "JOD", "QCS"), errors, limits):
        if not error <= limit:
            raise AssertionError(f"{display} {fps} MPS vs CPU {field} delta {error} exceeds {limit}")
        comparison += f" CPU {field} delta {error:.3g}"
    return comparison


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
    if device == "cuda":
        torch.cuda.empty_cache()  # Release the previous reference run's cached allocations.
    frame, buffer, capture = measure(app, folder, paths, selection + (",hdr-chipqa" if chip else ""),
                                     settings, live, custom_peak)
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
        assert tuple(result["inputs"][side]["transfer"] for side in ("left", "right")) == pair
        assert [f["pts_us"] for f in result["timeline"]] == [round(i * 1000/fps)*1000 for i in range(n)]
        model = result["models"]["cvvdp"]
        assert model["device"] == device and model["fallback"] == "none", model
        assert model["display"] == display and len(model["revision"]) == 40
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
        ref, test = prepared[0][:n], prepared[1][:n]
        jod, expected = predict(ref, test, display, device, fps)
        np.testing.assert_allclose(scores + [summary["value"]], expected + [jod], atol=1e-4, rtol=0,
                                   equal_nan=False, err_msg=f"{mode} vs whole-clip {device}")
        if chip and mode == "frame":
            skipped = [s for s in result["summaries"] if s["metric"] == "hdr-chipqa"]
            assert {s["side"] for s in skipped} == {"left", "right"}
            assert all(s["reason"] == "requires-sequence" and s["samples"] == s["excluded"] == 0 for s in skipped)
        if n > 1:
            assert summary["kind"] == "jod-equivalent" and summary["pooling"] == "cvvdp-jod"
            assert summary["qcs_lower"] == 2 and summary["qcs_upper"] == 10
            assert summary["worst_index"] == np.argmin(expected)
            assert abs(summary["qcs"] - 100*np.clip((np.array(expected)-2)/8, 0, 1).mean()) < .001
            if chip:
                model = result["models"]["hdr-chipqa"]
                assert model["warm"] == (mode == "capture" or "preload=on" in settings)
                assert model["experimental_hlg"] == ("hlg" in pair)
                sides = {s["side"]: s for s in result["summaries"] if s["metric"] == "hdr-chipqa"}
                assert set(sides) == {"left", "right"}
                for side, trc in zip(("left", "right"), pair):
                    s = sides[side]
                    assert s["status"] == "ok" and s["device"] == "cpu" and s["effective_transfer"] == trc
                    assert s["qcs_status"] == "not-applicable" and s["kind"] == "pooled-only"
        comparison = compare_cpu(ref, test, display, fps, scores, summary) if device == "mps" else ""
        print(f"PASS {device} {folder.name} {mode} {n} pairs, {jod:.6f} JOD{comparison}", flush=True)
    if not live:
        for field in ("summaries", "samples", "timeline"):
            assert buffer[field] == capture[field], field


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--device", choices=["cpu", "cuda", "mps"], default="cpu")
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
