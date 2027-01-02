"""Qualify an installed worker through the SDL player's real metric shortcuts.

Each run keeps original CSV/JSON exports, elapsed times, input identities
and a log in a new directory. No source footage or model downloads.
"""
import argparse
from dataclasses import dataclass
from fractions import Fraction
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import tempfile
import time

from check_metrics_exports import CVQA, check_mos, read_pair

try:
    import psutil
except ImportError:
    psutil = None  # optional sampling of player + descendants


@dataclass(frozen=True)
class Case:
    name: str
    left: str
    right: str
    metrics: str
    frames: int
    height: int = 1080
    rate: str = "30"
    buffer: int = 0
    settings: str = ""
    missing: bool = False
    exposure: bool = False

    @property
    def learned(self):
        return not self.missing and bool({"nr", CVQA, "simplevqa"}.intersection(self.metrics.split(",")))


SMOKE = [
    Case("sdr-short", "sdr", "sdr", "auto", 6),
    Case("pq-short", "pq", "pq", "auto,cambi", 6),
    Case("mixed-short", "hlg", "pq", "auto,cambi", 6),
    Case("preview", "hlg", "pq", "auto,cambi", 6, exposure=True),
    Case("missing", "pq", "pq", "auto,nr", 6, settings="cvqa-interval=0.1", missing=True),
]
RELEASE = [
    Case("sdr", "sdr", "sdr", "auto,nr", 300),
    Case("live", "sdr", "sdr", "auto,nr", 300, buffer=50),
    Case("restart", "sdr", "sdr", "auto,nr", 300, buffer=50),
    Case("native", "sdr", "sdr", "vmaf,nr", 300, settings="simplevqa-step=native"),
    Case("pq", "pq", "pq", "auto,nr", 300),
    Case("pq-missing", "pq", "pq", "auto,nr", 300, missing=True),
    Case("mixed", "hlg", "pq", "auto,nr", 300),
    Case("mixed-preview", "hlg", "pq", "auto,nr", 300, exposure=True),
    Case("hlg-uhd", "hlg", "hlg", "auto,cambi,nr", 6, 2160, "60000/1001", settings="cvqa-interval=0.05"),
    Case("pq-uhd", "pq", "pq", "auto,cambi,nr", 6, 2160, "30", settings="cvqa-interval=0.1"),
    Case("sdr-uhd", "sdr", "sdr", "vmaf,cvqa-hdr-nr", 6, 2160, "30000/1001", settings="cvqa-interval=0.1"),
]
BENCH = [Case(f"fixed-{n}", "sdr", "sdr", "vmaf,nr", n, settings="cvqa-interval=0.25")
         for n in (32, 64, 128, 256)]


def digest(path):
    with path.open("rb") as stream:
        return hashlib.sha256(stream.read()).hexdigest()


def fixture(root, trc, side, height=1080, rate="30", count=304):
    hdr = trc != "sdr"
    path = root / f"{side}-{trc}-{height}-{rate.replace('/', '_')}-{count}.mp4"
    if path.exists():
        return path
    width = height * 16 // 9
    filters = ["format=" + ("yuv420p10le" if hdr else "yuv420p")]
    if side == "test":
        filters.append("boxblur=10:2:enable='between(t,3,7)'")
    primaries = "bt2020" if hdr else "bt709"
    transfer = {"sdr": "bt709", "hlg": "arib-std-b67", "pq": "smpte2084"}[trc]
    # FFmpeg 9 can lose output-only tags. Mark frames after format conversion and blur.
    filters.append(f"setparams=color_primaries={primaries}:color_trc={transfer}")
    subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-f", "lavfi", "-i", f"testsrc2=s={width}x{height}:r={rate}",
                    "-vf", ",".join(filters), "-frames:v", str(count), "-threads", "4", "-c:v", "libx264",
                    "-preset", "veryfast", "-crf", "19" if side == "test" else "12", "-bf", "0", "-g", "30",
                    "-color_range", "tv", "-colorspace", "bt2020nc" if hdr else "bt709",
                    "-color_primaries", primaries, "-color_trc", transfer,
                    "-video_track_timescale", "60000", path], check=True)
    return path


def check_job(case, report, mode, n, device):
    job = report["job"]
    assert report["worker"]["protocol"] == "FIPC/3.5"
    assert job["mode"] == mode and job["coverage"] == "complete", job
    assert job["pairs"] == job["processed_pairs"] == job["submitted_pairs"] == len(report["timeline"]) == n, job
    assert job["height"] == case.height and job["width"] == case.height * 16 // 9
    fps = Fraction(case.rate)
    assert Fraction(job["fps_num"], job["fps_den"]) == fps, job
    for i, t in enumerate(report["timeline"]):
        expected = round(i * 1000000 / fps)
        assert all(abs(t[k] - expected) <= job["tick_us"] for k in ("pts_us", "left_pts_us", "right_pts_us")), t
    hdr = case.left != "sdr"
    for side, source in zip(("left", "right"), (case.left, case.right)):
        assert report["inputs"][side]["transfer"] == ("bt709" if source == "sdr" else source)
        assert report["inputs"][side]["primaries"] == ("bt709" if source == "sdr" else "bt2020")
    model = report["models"]["vmaf"]
    family = ("hdr_vmaf_v1.1.8" if hdr else "vmaf_v1.0.16") + ("_hfr" if fps > 30 else "")
    assert model["id"] == family + ("_3d0h" if case.height == 1080 else "_1d5h_2160")
    assert model["device"] == "cpu" and len(model["sha256"]) == 64
    assert model["hlg_to_pq_ref"] == (case.left == "hlg") and model["hlg_to_pq_dist"] == (case.right == "hlg")
    selected = case.metrics.split(",")
    native = {"vmaf"}
    if "auto" in selected:
        native.update(("pu21-" if hdr else "") + m for m in ("psnr", "ssim", "msssim"))
    per_side = set()
    if "nr" in selected or CVQA in selected:
        per_side.add(CVQA)
    if "nr" in selected and not hdr and mode != "frame":
        per_side.add("simplevqa")
    if "cambi" in selected:
        per_side.add("cambi")
    expected = {(m, "pair") for m in native} | {(m, s) for m in per_side for s in ("left", "right")}
    assert {(s["metric"], s["side"]) for s in report["summaries"]} == expected
    short = mode == "buffer" and 0 < case.buffer < 2 * fps
    assert job["status"] == ("partial" if case.missing or short else "complete"), job
    for s in report["summaries"]:
        metric = s["metric"]
        if metric == CVQA and (case.missing or short):
            assert s["status"] == "unavailable"
            assert s["reason"] == ("cvqa-not-configured" if case.missing else "need-two-complete-intervals"), s
            continue
        assert s["status"] == "ok", s
        assert s["device"] == (device if metric in (CVQA, "simplevqa") else "cpu"), s
        if metric in (CVQA, "simplevqa"):
            assert report["models"][metric]["fallback"] == "none"
        rows = [r for r in report["samples"] if r["metric"] == metric and r["side"] == s["side"]]
        step, offset = 1, 0
        if metric == CVQA:
            assert s["effective_transfer"] == ("pq" if hdr else "bt709")
            if mode != "frame":
                interval = float(case.settings.split("=")[1]) if case.settings.startswith("cvqa-interval=") else 1
                step = max(1, int(round(fps) * interval + .5))
                offset = step // 2
                assert report["sampling"][CVQA]["step"] == step
                check_mos(report, s)
        if metric == "simplevqa":
            step = 30 if case.name == "native" else 32
            assert report["sampling"]["simplevqa"]["step"] == step and report["sampling"]["simplevqa"]["tail_frames"] == n % step
        assert s["samples"] == n // step and not s["excluded"], s
        assert [r["index"] for r in rows] == [i*step + offset for i in range(n // step)]
        if len(rows) >= 2 and metric != "cambi":
            assert s["qcs_status"] == "ok", s
        else:
            assert s["qcs"] is None
        if metric == "vmaf" and n == 300 and case.left == case.right:
            assert 89 <= s["worst_index"] <= 211, s


def compare(first, second):
    for key in ("timeline", "samples", "summaries"):
        assert first[key] == second[key], (key, first["job"]["mode"], second["job"]["mode"])


def compare_cpu(actual, cpu):
    assert actual["timeline"] == cpu["timeline"]
    deltas = {}
    for group in ("samples", "summaries"):
        assert len(actual[group]) == len(cpu[group])
        for row, ref in zip(actual[group], cpu[group]):
            metric = row["metric"]
            assert all(row.get(k) == ref.get(k) for k in ("metric", "side", "index", "status"))
            if metric in (CVQA, "simplevqa") and row["status"] == "ok":
                delta = abs(row["value"] - ref["value"])
                assert delta < 1e-4, (metric, row, ref)
                deltas[metric] = max(deltas.get(metric, 0), delta)
    assert deltas, "no learned scores to compare"
    return deltas


def measure(command, env, folder):
    peak, children = None, set()
    start = time.monotonic()
    path = folder / "player.log"
    with path.open("wb") as log, path.open("rb") as reader, subprocess.Popen(
            command, env=env, cwd=folder, stdout=log, stderr=subprocess.STDOUT) as proc:
        try:
            player = psutil.Process(proc.pid) if psutil else None
            previous = b""
            while proc.poll() is None:
                # The SDL event script waits for successful job IDs on stdout.
                # A failed job writes to stderr and can never supply that ID.
                recent = previous + reader.read()
                if b" status=failed" in recent or b"PixVQA stopped unexpectedly" in recent:
                    raise RuntimeError(f"PixVQA failed. See {path}")
                previous = recent[-64:]
                if time.monotonic() - start > 1230:
                    raise TimeoutError(f"Player did not exit. See {path}")
                if player:
                    try:
                        children.update(player.children(recursive=True))
                        rss = sum(c.memory_info().rss for c in [player, *children] if c.is_running())
                        peak = max(peak or 0, rss)
                    except (psutil.NoSuchProcess, psutil.AccessDenied):
                        pass
                time.sleep(.25)
            if proc.returncode:
                raise RuntimeError(f"Player exited with status {proc.returncode}. See {path}")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            if children:
                _, alive = psutil.wait_procs(children, timeout=5)
                assert not alive, ("worker still running", alive)
    log = path.read_text(encoding="utf-8", errors="replace")
    timings = {k: int(v) for k, v in re.findall(r"metrics-window (\w+) (\d+) ms", log)}
    assert set(timings) == {"frame", "buffer", "capture"}, folder
    stats = dict(elapsed_ms=timings, peak_tree_rss_bytes=peak)
    present = re.search(r"metrics-window present (\d+) intervals, p95 ([0-9.]+) ms", log)
    if present:
        stats.update(present_intervals=int(present[1]), present_p95_ms=float(present[2]))
    if env.get("PIXVQA_TEST_RESTART"):
        assert log.count("Capture cancelled. The comparison changed.") == 1
        assert "PixVQA #4 " in log and "PixVQA #3 " not in log
    return stats


def run(case, root, media, app, backend, worker):
    folder = root / case.name
    folder.mkdir()
    print("Running", case.name, flush=True)
    inputs = [fixture(media, trc, side, case.height, case.rate, max(10, case.frames + 4))
              for trc, side in ((case.left, "ref"), (case.right, "test"))]
    device = backend if case.learned else "cpu"
    # Rounding 32/30 up to 1.066667 would wait for a 33rd frame while paused.
    seconds = (case.frames * 1000000 // Fraction(case.rate)) / 1000000
    settings = f"duration={seconds:.6f}:threads=8:device={device}:roi=full"
    if case.settings:
        settings += ":" + case.settings
    env = {k: v for k, v in os.environ.items() if not k.startswith("PIXVQA_TEST_")}
    env.update(PIXVQA_BIN=str(worker), PIXVQA_TEST_METRICS=case.metrics, PIXVQA_TEST_SETTINGS=settings,
               PIXVQA_TEST_BUFFER=str(case.buffer or case.frames), PIXVQA_TEST_EXPORT="1")
    if case.missing:
        env["PIXVQA_LEARNED_CONFIG"] = "none"
    if case.left != "sdr":
        env["PIXVQA_TEST_HDR"] = "1"
    if case.buffer:
        env["PIXVQA_TEST_LIVE"] = "1"
    if case.exposure:
        env["PIXVQA_TEST_EXPOSURE"] = "1"
    # The optional relay uses a fresh log per process. Exercise interruption
    # directly, since a cancelled transfer can require a second worker.
    verifier = env.get("PIXVQA_EXPORT_VERIFIER")
    if case.name == "restart":
        env["PIXVQA_TEST_RESTART"] = "1"
        verifier = None
    if verifier:
        verifier = str(Path(verifier).resolve())
        env.update(PIXVQA_REAL_BIN=str(worker), PIXVQA_BIN=verifier, PIXVQA_REPLY_LOG="replies.fipc")
    stats = measure([app, "metrics-window", *inputs], env, folder)
    paths = sorted(folder.glob("*.json"))
    assert not list(folder.glob("*.part")) and len(paths) == len(list(folder.glob("*.csv"))) == 3
    if verifier:
        subprocess.run([verifier, folder / "replies.fipc", *paths], check=True, timeout=60)
    frame, buffer, capture = [read_pair(path) for path in paths]
    check_job(case, frame, "frame", 1, device)
    check_job(case, buffer, "buffer", case.buffer or case.frames, device)
    check_job(case, capture, "capture", case.frames, device)
    if not case.buffer:
        compare(buffer, capture)
    assert frame["timeline"] == buffer["timeline"][:1] == capture["timeline"][:1]
    stats["models"] = {
        metric: {k: v for k, v in model.items() if k.startswith("peak_") or k in ("device", "id")}
        for metric, model in capture["models"].items()
    }
    stats.update(inputs={f.name: digest(f) for f in inputs}, worker=capture["worker"],
                 player=capture["job"]["player_version"], settings=settings,
                 capture_fps=1000 * case.frames / stats["elapsed_ms"]["capture"])
    print(f"PASS {case.name} {case.frames} pairs at {stats['capture_fps']:.2f} processed pairs/s", flush=True)
    return stats, capture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--suite", choices=["smoke", "release", "benchmark"], default="smoke")
    parser.add_argument("--device", choices=["cpu", "cuda", "mps"], default="cpu")
    parser.add_argument("--compare-cpu", action="store_true", help="repeat learned cases on CPU and compare capture scores")
    parser.add_argument("--output", type=Path, help="new directory for exports, logs and measurements")
    parser.add_argument("--case", action="append", choices=[c.name for c in SMOKE + RELEASE + BENCH],
                        help="run a named case instead of the suite, repeatable")
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification needs Python assertions")
    if not os.getenv("PIXVQA_BIN"):
        parser.error("set PIXVQA_BIN to the installed worker executable")
    worker = Path(os.environ["PIXVQA_BIN"]).resolve(strict=True)
    app = args.app.resolve(strict=True)
    cases = {"smoke": SMOKE, "release": SMOKE + RELEASE, "benchmark": BENCH}[args.suite]
    if args.case:
        cases = [c for c in SMOKE + RELEASE + BENCH if c.name in args.case]
    if args.compare_cpu and args.device == "cpu":
        parser.error("--compare-cpu requires --device cuda or mps")
    if args.device != "cpu" and not any(c.learned for c in cases):
        parser.error("select a case with learned models, e.g. --case fixed-64")
    if args.output:
        root = args.output.resolve()
        root.mkdir(parents=True)
    else:
        root = Path(tempfile.mkdtemp(prefix="pixvqa-qualification-"))
    print("Results in", root, flush=True)
    if psutil is None:
        print("Install psutil to sample process memory and check worker shutdown.", flush=True)
    if args.compare_cpu:
        (root / "cpu").mkdir()
    result = dict(system=platform.platform(), cpu=platform.processor(), logical_cpus=os.cpu_count(),
                  total_ram_bytes=psutil.virtual_memory().total if psutil else None, cases={},
                  worker_sha256=digest(worker), player_test_sha256=digest(app), suite=args.suite,
                  device=args.device, qualification_sha256=digest(Path(__file__)),
                  ffmpeg=subprocess.check_output(["ffmpeg", "-version"], text=True).splitlines()[0])
    reference = {}
    baselines = {"preview": "mixed-short", "live": "sdr", "restart": "sdr", "mixed-preview": "mixed"}
    with tempfile.TemporaryDirectory() as tmp:
        for case in cases:
            stats, capture = run(case, root, Path(tmp).resolve(), app, args.device, worker)
            if args.compare_cpu and case.learned:
                _, cpu = run(case, root / "cpu", Path(tmp).resolve(), app, "cpu", worker)
                stats["max_cpu_delta"] = compare_cpu(capture, cpu)
                print("Maximum score differences from CPU", stats["max_cpu_delta"], flush=True)
            if case.name in ("mixed-short", "sdr", "mixed", "pq"):
                reference[case.name] = capture
            baseline = baselines.get(case.name)
            if baseline in reference:
                compare(reference[baseline], capture)
            if case.name == "pq-missing" and "pq" in reference:
                for key in ("samples", "summaries"):
                    assert [r for r in reference["pq"][key] if r["side"] == "pair"] == [
                        r for r in capture[key] if r["side"] == "pair"
                    ]
            result["cases"][case.name] = stats
            (root / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
