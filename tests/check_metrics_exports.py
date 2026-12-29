"""Round-trip video-compare's v2 reports with independent standard-library readers."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
import json
import math
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
CVQA = "cvqa-hdr-nr"


def unique(fields):
    result = dict(fields)
    assert len(result) == len(fields), fields
    return result


def reject_constant(token):
    raise ValueError(f"invalid JSON number {token}")


def compare_csv(path, report):
    job = report["job"]
    common = dict(schema_version=2, job_id=job["job_id"], export_id=job["export_id"],
                  mode=job["mode"], job_status=job["status"])
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream, strict=True)
        assert len(set(reader.fieldnames)) == len(reader.fieldnames)
        rows = list(reader)
    expected = []
    for group in ("job", "options", "worker", "settings"):
        for field, value in report[group].items():
            expected.append(dict(record=group, field=field, data=value))
    for group, table, key in (("input", "inputs", "side"), ("model", "models", "metric"), ("sampling", "sampling", "metric")):
        for name, metadata in report[table].items():
            for field, value in metadata.items():
                expected.append(dict(record=group, field=field, data=value, **{key: name}))
    for group, record in (("timeline", "pair"), ("summaries", "summary"), ("samples", "sample")):
        expected.extend(dict(record=record, **item) for item in report[group])
    assert len(expected) == len(rows), path
    for actual, required in zip(rows, expected):
        required.update(common)
        assert set(required) <= set(actual) and None not in actual
        for key, cell in actual.items():
            value = required.get(key)
            if isinstance(value, bool):
                value = str(value).lower()
            elif isinstance(value, str) and value and value[0] in "=+-@" + "\t\r\n'":
                value = "'" + value
            elif isinstance(value, (int, float)):
                assert type(value)(cell) == value, (key, cell, value)
                continue
            assert cell == (value or ""), (key, cell, value)
    return rows


def number(row):
    if row["status"] == "positive-infinity":
        assert not row["value"]
        return math.inf
    assert row["status"] == "ok" and math.isfinite(float(row["value"]))
    return float(row["value"])


def validate_trace(summaries, samples):
    identities = {(s["metric"], s["side"]) for s in summaries}
    assert len(identities) == len(summaries)
    assert all((s["metric"], s["side"]) in identities for s in samples)
    for s in summaries:
        rows = [r for r in samples if (r["metric"], r["side"]) == (s["metric"], s["side"])]
        assert all(r.get("estimated_mos") in (None, "") for r in rows)
        if s["metric"] != CVQA or s["kind"] != "sampled" or s["status"] != "ok":
            assert s["estimated_mos"] in (None, "") and not s["mos_method"] and not s["mos_version"]
        valid = [r for r in rows if r["status"] != "unavailable"]
        indices = [int(r["index"]) for r in rows]
        assert indices == sorted(set(indices))
        if s["kind"] == "pooled-only":
            assert not rows and not s["samples"] and not s["minimum"] and not s["qcs"]
            assert s["minimum_status"] == s["qcs_status"] == "not-applicable"
            continue
        assert int(s["samples"]) == len(valid) and int(s["excluded"]) == len(rows) - len(valid)
        if s["status"] == "unavailable":
            assert not s["value"] and s["reason"]
        if s["minimum_status"] == "not-applicable":
            assert not s["minimum"] and not s["qcs"] and len(rows) <= 1
            continue
        if valid:
            minimum = min(valid, key=number)
            worst = max(valid, key=number) if s["lower_is_better"] in ("true", True) else minimum
            assert minimum["value"] == s["minimum"] and minimum["status"] == s["minimum_status"]
            assert worst["index"] == s["worst_index"] and worst["pts_us"] == s["worst_pts_us"]
        if s["metric"] == "cambi":
            assert s["qcs_status"] == "not-applicable" and s["qcs_lower"] in (None, "") and s["qcs_upper"] in (None, "")
            if valid:
                assert s["pooling"] == "mean"
                assert math.isclose(number(s), math.fsum(map(number, valid))/len(valid), abs_tol=1e-10)
        if s["pooling"] == "mean-fp32" and valid:
            assert s["kind"] == "window"
            assert abs(number(s) - math.fsum(map(number, valid))/len(valid)) < 2e-6
        if s["qcs_status"] != "ok":
            assert s["qcs"] in (None, "")
            continue
        lo, hi = float(s["qcs_lower"]), float(s["qcs_upper"])
        assert hi > lo and len(valid) >= 2
        expected = 100 * math.fsum(min(1, max(0, (number(r) - lo) / (hi - lo))) for r in valid) / len(valid)
        assert abs(float(s["qcs"]) - expected) < 1e-9, s
        if s["metric"] in ("psnr", "pu21-psnr"):
            mse = math.fsum(10 ** (-number(r) / 10) for r in valid) / len(valid)
            assert s["pooling"] == "mean-mse"
            assert math.isclose(number(s), -10 * math.log10(mse) if mse else math.inf, abs_tol=1e-6)
        if s["metric"] == "vmaf":
            assert s["pooling"] == "mean"
            assert abs(number(s) - math.fsum(map(number, valid)) / len(valid)) < 1e-6
        if s["metric"] == CVQA:
            assert s["pooling"] == "calibrated-raw-mean"
            assert abs(float(s["raw"]) - math.fsum(float(r["raw"]) for r in valid) / len(valid)) < 1e-6


def read_pair(path):
    report = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique, parse_constant=reject_constant)
    assert report["schema_version"] == 2 and report["job"]["export_id"] == path.stem
    rows = compare_csv(path.with_suffix(".csv"), report)
    validate_trace([r for r in rows if r["record"] == "summary"], [r for r in rows if r["record"] == "sample"])
    validate_trace(report["summaries"], report["samples"])
    job = report["job"]
    timeline = report["timeline"]
    assert len(timeline) == job["pairs"] <= job["submitted_pairs"]
    if timeline:
        assert timeline[0]["pts_us"] == job["start_pts_us"] and timeline[-1]["pts_us"] == job["last_pts_us"]
        assert timeline[0]["shift_us"] == job["start_shift_us"]
    for i, t in enumerate(timeline):
        assert t["index"] == i
        for side in ("left", "right"):
            key = t[side + "_key"]
            if not i:
                assert key == report["inputs"][side]["first_key"]
                assert t[side + "_pts_us"] == job["start_" + side + "_pts_us"]
            pts = t[side + "_pts_us"]
            assert int(key.split(":")[0]) == (-(1 << 63) if pts is None else pts)
    for metric, plan in report["sampling"].items():
        step = plan["step"]
        assert 0 <= plan["offset"] < step and plan["minimum"] > 0
        assert (plan["intervals"], plan["tail_frames"]) == divmod(len(timeline), step)
        for summary in report["summaries"]:
            if summary["metric"] != metric or not summary["input"] or summary["kind"] == "pooled-only":
                continue
            trace = [s for s in report["samples"] if s["metric"] == metric and s["side"] == summary["side"]]
            assert [s["index"] for s in trace] == [i * step + plan["offset"] for i in range(plan["intervals"])]
    for row in report["samples"]:
        assert timeline[row["index"]].items() <= row.items()
    return report


def offline(root, client):
    def run(name, case=None, **kwargs):
        folder = root / (case or name)
        folder.mkdir(exist_ok=True)
        args = [client, "--export-case", name]
        if name == "seal":
            return subprocess.Popen(args, cwd=folder, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True)
        output = subprocess.run(args, cwd=folder, stdout=subprocess.PIPE, timeout=15, **kwargs)
        output.check_returncode()
        return folder

    stem = "left_right_metrics_0001"
    for name in ("off", "cancel", "json", "csv", "both", "simple", "windows", "failed-windows", "frame", "failed", "names", "disabled", "no-qcs"):
        folder = root / name
        shutil.copytree(TESTS / "fixtures", folder / "tests" / "fixtures")
        if name in ("disabled", "no-qcs"):
            fixture = folder / "tests" / "fixtures" / "fipc35.golden"
            data = fixture.read_text()
            if name == "disabled":
                data = data.replace("qcs=on", "qcs=off")
            reason = "disabled" if name == "disabled" else "irregular-cadence"
            fixture.write_text(data.replace("qcs=100 qcs-reason=none", f"qcs=none qcs-reason={reason}"))
        run(name)
        expected = [] if name in ("off", "cancel") else [name] if name in ("json", "csv") else ["csv", "json"]
        assert sorted(p.suffix[1:] for p in folder.iterdir() if p.is_file()) == expected
        if name == "csv":
            with (folder / (stem + ".csv")).open(newline="", encoding="utf-8") as file:
                assert sum(r["record"] == "sample" for r in csv.DictReader(file)) == 4
        if name == "json":
            assert len(json.loads((folder / (stem + ".json")).read_text())["samples"]) == 4
        if len(expected) != 2:
            continue
        path = next(folder.glob("*.json"))
        assert all(t not in path.read_text(encoding="utf-8") for t in ("private/", "token", "secret"))
        report = read_pair(path)
        status = report["job"]["status"]
        if name in ("simple", "windows", "frame"):
            assert all(report["job"][k] is None for k in ("reference", "test", "roi_x", "roi_y", "roi_width", "roi_height"))
            assert all(side["nr_roi"] for side in report["inputs"].values())
        if name == "failed-windows":
            assert status == "unavailable" and report["summaries"][0]["reason"] == "out-of-memory"
            model = report["models"]["simplevqa"]
            assert (model["peak_rss_bytes"], model["peak_allocated_bytes"], model["peak_reserved_bytes"]) == (1024, 256, 512)
        elif name == "windows":
            job = report["job"]
            assert report["sampling"]["simplevqa"]["strategy"] == "fixed" and report["sampling"]["simplevqa"]["step"] == report["sampling"]["simplevqa"]["window"] == 32
            assert report["sampling"]["simplevqa"]["tail_frames"] == 1 and report["sampling"]["simplevqa"]["intervals"] == 2
            assert [r["index"] for r in report["samples"]] == [0, 32]
            score, = report["summaries"]
            assert score["qcs"] == 56.25 and score["minimum"] == 2.25 and score["worst_pts_us"] == 1280000
        elif name == "simple":
            assert report["sampling"]["simplevqa"]["strategy"] == "native"
            assert report["summaries"][0]["samples"] == 8 and not report["options"]["qcs_enabled"]
            assert report["timeline"][-1]["shift_us"] == -25000
        elif name == "no-qcs":
            assert status == "complete" and report["options"]["qcs_enabled"]
            assert all(s["qcs_status"] == "unavailable" and s["qcs_reason"] == "irregular-cadence"
                       and s["qcs"] is None for s in report["summaries"])
        elif name == "disabled":
            assert not report["options"]["qcs_enabled"] and status == "complete"
            assert all(s["qcs_status"] == "disabled" and s["qcs"] is None for s in report["summaries"])
        elif name == "failed":
            assert status == "failed" and report["job"]["error"] and not report["samples"] and not report["summaries"]
        elif name == "frame":
            assert status == "partial" and report["job"]["swapped"]
            assert report["samples"][0]["reason"] == "out-of-memory" and report["samples"][1]["value"] == 7.4
            assert report["timeline"][0]["left_key"] == "-123:3" and report["job"]["start_pts_us"] == 7000
        elif name == "names":
            assert report["inputs"]["left"]["name"] == '=Hé,"llo"\n%05d.mkv'
            assert report["inputs"]["right"]["name"] == "@測試.mp4" and "%05d" not in path.stem
        else:
            assert status == "complete" and report["inputs"]["right"]["name"] == "right.mkv"
            assert all(r["status"] == "positive-infinity" and r["qcs"] == 100 for r in report["summaries"])

    for action in ("cancel", "terminate", "race", "disk"):
        case = "publish-" + action
        folder = root / case
        shutil.copytree(TESTS / "fixtures", folder / "tests" / "fixtures")
        if action == "disk":
            if hasattr(signal, "SIGXFSZ"):
                import resource

                def small_files():
                    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
                    resource.setrlimit(resource.RLIMIT_FSIZE, (512, 512))

                run("disk", case, preexec_fn=small_files)
                assert not list(folder.glob(stem + "*"))
            continue
        with run("seal", case) as proc:
            assert proc.stdout.readline().strip() == "closed"
            assert len(list(folder.glob("*.part"))) == 2 and not list(folder.glob("*.json"))
            if action == "terminate":
                proc.terminate()
                proc.wait(timeout=5)
                assert not list(folder.glob("*.json")) and not list(folder.glob("*.csv"))
                continue
            if action == "race":
                target = folder / (stem + ".csv")
                target.write_bytes(b"existing")
                proc.communicate("publish\n", timeout=5)
                assert proc.returncode and target.read_bytes() == b"existing"
            else:
                proc.communicate("cancel\n", timeout=5)
                assert not proc.returncode and not list(folder.glob("*.csv"))
            assert not list(folder.glob("*.part")) and not list(folder.glob("*.json"))

    folder = root / "both"
    original = {p: p.read_bytes() for p in folder.glob(stem + ".*")}
    stale = folder / (stem + "_2.part")
    stale.write_bytes(b"incomplete")
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(run, ["both"] * 4))
    assert stale.read_bytes() == b"incomplete" and all(p.read_bytes() == data for p, data in original.items())
    assert len(list(folder.glob("*.json"))) == len(list(folder.glob("*.csv"))) == 5
    for index in range(3, 7):
        read_pair(folder / f"{stem}_{index}.json")
    print("PASS report round-trip, mixed results, infinity, pooled-only, interruptions, I/O errors and collisions")


def check_mos(report, summary):
    height = report["inputs"][summary["side"]]["height"]
    assert summary["mos_height"] == height
    assert summary["mos_method"] == ("anchor" if height in (1080, 2160) else
                                     "interpolated" if 1080 < height < 2160 else "extrapolated")
    assert summary["mos_version"] and not summary["mos_reason"]
    assert 1 <= summary["estimated_mos"] <= 5


def jobs(folder):
    assert not list(folder.glob("*.part"))
    assert len(list(folder.glob("*.csv"))) == len(list(folder.glob("*.json"))) == 3
    reports = sorted((read_pair(p) for p in folder.glob("*.json")), key=lambda r: r["job"]["job_id"])
    for i, report in enumerate(reports, 1):
        job = report["job"]
        assert job["job_id"] == i and job["pairs"] == job["processed_pairs"]
        assert report["worker"]["protocol"] == "FIPC/3.5" and report["worker"]["version"]
        assert report["options"]["export"] == "both"
        assert all(side["rgb_depth"] == 16 and side["primaries"] == "bt2020" for side in report["inputs"].values())
        for s in report["summaries"]:
            if s["status"] != "ok" or s["metric"] != CVQA:
                continue
            assert s["effective_transfer"] == "pq" and s["device"] == report["models"][CVQA]["device"]
            if job["mode"] == "frame":
                assert s["kind"] == "single-frame-estimate" and not s["qcs"]
                continue
            check_mos(report, s)
            step = report["sampling"][CVQA]["step"]
            assert s["kind"] == "sampled" and s["samples"] == report["sampling"][CVQA]["intervals"] == job["pairs"] // step
            assert report["sampling"][CVQA]["tail_frames"] == job["pairs"] % step
            indices = [r["index"] for r in report["samples"] if r["side"] == s["side"] and r["metric"] == CVQA]
            assert indices == [k * step + step // 2 for k in range(s["samples"])]
    return reports


def hdr(folder, pair, uhd, missing=False):
    frame, buffer, capture = jobs(folder)
    fps = 60 if uhd else 30
    for report, mode in zip((frame, buffer, capture), ("frame", "buffer", "capture")):
        job = report["job"]
        assert job["mode"] == mode and job["status"] == ("partial" if missing else "complete")
        assert job["coverage"] == "complete" and job["pairs"] == (1 if mode == "frame" else 6)
        assert (job["fps_num"], job["fps_den"]) == (fps, 1)
        assert job["requested_s"] == (6 / fps if mode == "capture" else None)
        assert job["height"] == (2160 if uhd else 1080) and job["width"] == (3840 if uhd else 1920)
        model = report["models"]["vmaf"]
        assert model["id"] == ("hdr_vmaf_v1.1.8_hfr_1d5h_2160" if uhd else "hdr_vmaf_v1.1.8_3d0h")
        assert len(model["sha256"]) == 64 and model["device"] == "cpu"
        assert model["color_ref"] == model["color_dist"] == "limited:bt2020:pq:bt2020nc"
        scores = {s["side"]: s for s in report["summaries"]}
        assert set(scores) == {"pair", "left", "right"}
        for side, source, tag in zip(("left", "right"), pair.split("-"), ("ref", "dist")):
            picture = report["inputs"][side]
            assert picture["transfer"] == source and model["hlg_to_pq_" + tag] == (source == "hlg")
            if source == "hlg":
                assert picture["hlg_peak_nits"] == 1000 and abs(picture["hlg_system_gamma"] - 1.2) < 1e-6
            assert scores[side]["metric"] == CVQA
            if missing:
                assert scores[side]["reason"] == "cvqa-not-configured" and CVQA not in report["models"]
            else:
                assert scores[side]["status"] == "ok" and len(report["models"][CVQA]["checkpoint_sha256"]) == 64
        vmaf = scores["pair"]
        assert vmaf["metric"] == "vmaf" and vmaf["effective_transfer"] == "pq"
        assert [r["pts_us"] for r in report["samples"] if r["metric"] == "vmaf"] == [
            ((1000 * i + fps // 2) // fps) * 1000 for i in range(job["pairs"])]
        if mode != "frame":
            assert vmaf["kind"] == "per-frame"
            if missing:
                assert CVQA not in report["sampling"]
            else:
                assert report["sampling"][CVQA]["step"] == 2
            assert (vmaf["qcs_lower"], vmaf["qcs_upper"]) == (70, 100)
            assert abs(vmaf["value"] - (72.539859 if uhd else 98.506601)) < 1e-4
    for key in ("timeline", "summaries", "samples"):
        assert buffer[key] == capture[key], (pair, key)
    print(f"PASS {fps} fps {pair} frame, buffer and capture exports" + (" with skipped CVQA" if missing else ""))
    return buffer


def midpoints(folder):
    capture, buffer, short = jobs(folder)
    for report, mode, pairs in zip((capture, buffer, short), ("capture", "buffer", "capture"), (48, 50, 34)):
        job = report["job"]
        assert job["pairs"] == pairs and job["mode"] == mode and report["sampling"][CVQA]["step"] == 8
        assert report["options"]["qcs_ranges"] == "cvqa-hdr-nr:7:8"
        assert job["start_pts_us"] == (533000 if report is short else 0)
        for s in report["summaries"]:
            if s["metric"] == CVQA:
                assert (s["qcs_lower"], s["qcs_upper"]) == (7, 8)
                hlg = report["inputs"][s["side"]]["transfer"] == "hlg"
                assert s["worst_index"] == (12 if hlg else 4)
                assert abs(s["qcs"] - (78.83541032 if hlg else 85.10372518)) < 0.001
    assert short["job"]["swapped"] and short["job"]["reference"] == "right-1"
    assert short["job"]["status"] == "partial" and short["job"]["coverage"] == "partial-eof"
    assert capture["timeline"] == buffer["timeline"][:48]
    print("PASS custom QCS bounds, midpoint indices, swapped sides, tail frames and partial EOF")


def simplevqa(root, run):
    tags = "setparams=color_primaries=bt709:color_trc=bt709"
    for quality in (2, 20):
        subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-f", "lavfi", "-i", "testsrc2=s=1920x1080:r=25",
                        "-vf", tags, "-frames:v", "68", "-an", "-c:v", "mpeg4", "-q:v", str(quality), "-threads", "4",
                        "-color_primaries", "bt709", "-colorspace", "bt709", "-color_trc", "bt709",
                        root / f"sdr{quality}.mp4"], check=True)
    folder = run("windows", "simplevqa", "sdr2.mp4", "sdr20.mp4")
    buffer, capture = [read_pair(p) for p in sorted(folder.glob("*.json"))]
    for key in ("timeline", "summaries", "samples"):
        assert buffer[key] == capture[key], key
    for report, mode in ((buffer, "buffer"), (capture, "capture")):
        job = report["job"]
        assert job["mode"] == mode and job["pairs"] == 64 and job["status"] == "complete"
        assert report["sampling"]["simplevqa"]["strategy"] == "fixed" and report["sampling"]["simplevqa"]["step"] == 32
        assert report["sampling"]["simplevqa"]["intervals"] == 2 and report["sampling"]["simplevqa"]["tail_frames"] == 0
        assert {(s["metric"], s["side"]) for s in report["summaries"]} == {
            ("vmaf", "pair"), (CVQA, "left"), (CVQA, "right"), ("simplevqa", "left"), ("simplevqa", "right")}
        for s in report["summaries"]:
            assert s["status"] == s["qcs_status"] == "ok"
            if s["metric"] == CVQA:
                check_mos(report, s)
            if s["metric"] == "simplevqa":
                assert (s["qcs_lower"], s["qcs_upper"]) == (3, 4)
                windows = [r for r in report["samples"] if r["metric"] == "simplevqa" and r["side"] == s["side"]]
                assert [(r["index"], r["pts_us"]) for r in windows] == [(0, 0), (32, 1280000)]
    print("PASS 64-frame SDR SimpleVQA windows, CVQA, VMAF and custom QCS in both modes")

    # Different source heights on the same canvas. Both NR metrics should
    # survive even when VMAF cannot score the selected geometry.
    for height in (720, 1440):
        subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-i", root / "sdr20.mp4",
                        "-vf", f"scale=-2:{height},{tags}", "-c:v", "mpeg4", "-q:v", "8", "-threads", "4",
                        "-color_primaries", "bt709", "-colorspace", "bt709", "-color_trc", "bt709",
                        root / f"source{height}.mp4"], check=True)
    mixed = run("mos", "simplevqa", "source720.mp4", "source1440.mp4")
    buffer, capture = [read_pair(p) for p in sorted(mixed.glob("*.json"))]
    for report in (buffer, capture):
        results = {s["side"]: s for s in report["summaries"] if s["metric"] == CVQA}
        for side, height in (("left", 720), ("right", 1440)):
            assert results[side]["mos_height"] == height
            check_mos(report, results[side])
    assert buffer["summaries"] == capture["summaries"]
    print("PASS independent 720p and 1440p CVQA MOS on a common canvas in both modes")


def playback(root, app, windows=False):
    env = dict(os.environ, PIXVQA_TEST_CVQA="1", PIXVQA_TEST_EXPORT="1")
    env["PIXVQA_BIN"] = str(Path(env["PIXVQA_BIN"]).resolve())
    uhd = bool(env.get("PIXVQA_TEST_VMAF_UHD"))
    verifier = env.get("PIXVQA_EXPORT_VERIFIER")
    if verifier:
        verifier = str(Path(verifier).resolve())
        env.update(PIXVQA_REAL_BIN=env["PIXVQA_BIN"], PIXVQA_BIN=verifier, PIXVQA_REPLY_LOG="replies.fipc")

    def run(case, scenario, left, right, **extra):
        folder = root / case
        folder.mkdir()
        proc = subprocess.run([app, scenario, root / left, root / right], cwd=folder, env=dict(env, **extra),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=240)
        if proc.returncode:
            print(proc.stdout.decode(errors="replace"))
            proc.check_returncode()
        if verifier:
            reports = sorted(folder.glob("*.json")) + sorted(folder.glob("*.csv"))
            subprocess.run([verifier, folder / "replies.fipc", *reports], check=True, timeout=30)
        return folder

    if windows:
        return simplevqa(root, run)
    generator = TESTS / "generate_integration_media.sh"
    subprocess.run([generator, root, "--vmaf"], check=True)
    reference = None
    for case in ("hlg-hlg", "pq-pq", "hlg-pq", "missing"):
        missing = case == "missing"
        pair = "hlg-pq" if missing else case
        left, right = pair.split("-")
        folder = run(case, "hdr-vmaf", f"metrics_ref_{left}.mkv", f"metrics_test_{right}.mkv",
                     **({"PIXVQA_LEARNED_CONFIG": "none"} if missing else {}))
        result = hdr(folder, pair, uhd, missing)
        if reference is None:
            reference = result
        # The independent HLG/PQ encodings represent the same pictures.
        assert result["samples"] == [r for r in reference["samples"] if not missing or r["metric"] == "vmaf"]
    if not uhd:
        subprocess.run([generator, root, "--metrics"], check=True)
        midpoints(run("sequence", "hdr-sequence-metrics", "metrics_sequence_hlg.mkv", "metrics_sequence_pq.mkv"))


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Run export checks without Python optimization")
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--client", type=Path)
    mode.add_argument("--playback", type=Path)
    mode.add_argument("--simplevqa", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        if args.client:
            offline(Path(tmp), args.client.resolve())
        elif args.simplevqa:
            playback(Path(tmp), args.simplevqa.resolve(), windows=True)
        else:
            playback(Path(tmp), args.playback.resolve())
