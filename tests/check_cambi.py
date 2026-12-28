"""Validate M, Ctrl+M and Alt+M against the pinned libvmaf CAMBI extractor."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

from hdr_metrics import measure, pq

WIDTH, HEIGHT = 1920, 1080


def video(path, trc, rows):
    # Lossless, full-range RGB. Vary quantization on a non-neutral ramp,
    # including after the buffer. Every row of a given frame is identical.
    with subprocess.Popen(["ffmpeg", "-v", "error", "-f", "rawvideo", "-pixel_format", "rgb48le",
                           "-video_size", f"{WIDTH}x{HEIGHT}", "-framerate", "30", "-i", "-",
                           "-pix_fmt", "gbrp16le", "-color_range", "pc", "-colorspace", "rgb",
                           "-color_primaries", "bt2020", "-color_trc", "arib-std-b67" if trc == "hlg" else "smpte2084",
                           "-c:v", "ffv1", "-threads", "3", "-level", "3", path], stdin=subprocess.PIPE) as p:
        for row in rows:
            p.stdin.write(row.tobytes()*HEIGHT)
        p.stdin.close()
        if p.wait():
            raise subprocess.CalledProcessError(p.returncode, p.args)


def oracle(root, rows):
    # Compute limited-range PQ luma independently. CAMBI ignores chroma.
    raw = root / "input.yuv"
    output = root / "reference.json"
    rgb = rows.astype(np.float64) / 65535
    y = np.floor(64.5 + 876 * (rgb @ [.2627, .6780, .0593])).astype("<u2")
    with raw.open("wb") as stream:
        for row in y:
            stream.write(row.tobytes()*HEIGHT)
            stream.write(b"\x00\x02" * (WIDTH*HEIGHT//2))
    subprocess.run([os.environ.get("VMAF_CLI", "vmaf"), "-r", raw, "-d", raw, "-w", str(WIDTH),
                    "-h", str(HEIGHT), "-p", "420", "-b", "10", "--no_prediction", "--feature",
                    "cambi=cambi_eotf=pq", "--threads", "1", "--json", "-o", output, "--quiet"], check=True)
    data = json.loads(output.read_text())
    output.unlink()
    return np.array([f["metrics"]["cambi_ceot_pq"] for f in data["frames"]])


def check(app, root, name, pair, expected, *, peak=1000, live=False, vmaf=False, right_only=False):
    folder = root / name
    folder.mkdir()
    paths = [root / f"{trc}.mkv" for trc in pair]
    options = "device=cpu:duration=" + ("0.4" if live else "0.2")
    if right_only:
        options += ":nr-sides=right"
    reports = measure(app, folder, paths, "cambi,vmaf" if vmaf else "cambi", options, live, peak == 600)
    traces = []
    for report, mode, n in zip(reports, ("frame", "buffer", "capture"), (1, 6, 12 if live else 6)):
        job = report["job"]
        assert (job["mode"], job["pairs"], job["status"]) == (mode, n, "complete"), job
        assert [p["pts_us"] for p in report["timeline"]] == [round(i * 1000/30)*1000 for i in range(n)]
        model = report["models"]["cambi"]
        assert model["depth"] == 10 and model["lower_is_better"] and model["range"] == "limited"
        assert model["device"] == "cpu" and model["libvmaf"] and model["commit"]
        if vmaf:
            v, = [s for s in report["summaries"] if s["metric"] == "vmaf"]
            assert v["status"] == "ok" and (n == 1 or v["qcs_status"] == "ok")
        assert report["options"]["qcs_enabled"] == (vmaf and n > 1)
        summaries = [s for s in report["summaries"] if s["metric"] == "cambi"]
        assert [s["side"] for s in summaries] == (["right"] if right_only else ["left", "right"])
        trace = {}
        for s in summaries:
            side = s["side"]
            trc = pair[0] if side == "left" else pair[1]
            assert report["inputs"][side]["transfer"] == trc
            assert s["effective_transfer"] == "pq" and s["device"] == "cpu"
            assert s["qcs_status"] == "not-applicable" and s["qcs"] is None
            assert s["kind"] == ("frame" if n == 1 else "per-frame")
            rows = [r for r in report["samples"] if r["metric"] == "cambi" and r["side"] == side]
            assert [r["index"] for r in rows] == list(range(n))
            assert all(r["effective_transfer"] == "pq" for r in rows)
            trace[side] = [r["value"] for r in rows]
            reference = expected[trc, peak if side == "left" else 1000][:n]
            np.testing.assert_allclose(trace[side], reference, rtol=0, atol=1e-6)
            assert abs(s["value"] - reference.mean()) < 1e-6
        traces.append(trace)
    for side in traces[0]:
        assert traces[0][side] == traces[1][side][:1]
        assert traces[1][side] == traces[2][side][:6]
    print(f"PASS CAMBI {name}, frame / buffer / capture, {len(traces[2]['right'])} captured pairs", flush=True)
    return traces[2]


def main(app, root):
    step = np.array([64, 128, 256, 96, 192, 64, 256, 128, 64, 192, 208, 112, 80, 48, 96])[:, None]
    y = 9000 + (30000*np.arange(WIDTH)//(WIDTH-1))//step*step
    rows = np.stack((y, y+2160, y//2+2900), -1).astype("<u2")
    for trc in ("hlg", "pq"):
        video(root / f"{trc}.mkv", trc, rows)
    expected = {("pq", 1000): oracle(root, rows)}
    for peak in (1000, 600):
        expected["hlg", peak] = oracle(root, pq(rows, peak))
    assert all(np.ptp(scores) > 1 for scores in expected.values())
    mixed = ("hlg", "pq")
    base = check(app, root, "mixed", mixed, expected, live=True)
    changed = check(app, root, "peak600", mixed, expected, peak=600, live=True)
    assert changed["left"] != base["left"] and changed["right"] == base["right"]
    assert check(app, root, "with-vmaf", mixed, expected, vmaf=True, live=True) == base
    check(app, root, "two-hlg-peaks", ("hlg", "hlg"), expected, peak=600)
    check(app, root, "pq-right", ("pq", "pq"), expected, right_only=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(sys.argv[1]).resolve(), Path(tmp))
