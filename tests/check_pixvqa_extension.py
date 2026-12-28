"""Add four metric rows to an isolated contract and replay one mixed buffer."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

from check_metrics_exports import read_pair


ROWS = """
      {"probe-frame", M::Pair,         M::Model, "mean", {0, 10}, "Frame"},
      {"probe-late",  M::PairSequence, M::Jod,   "mean", {0, 10}, "Late"},
      {"probe-side",  M::Side,         M::Model, "mean", {0, 10}, "Side", M::Scalar, {"probe-sides"}},
      {"probe-pool",  M::SideSequence, M::Model, "sequence-regression", {}, "Pool", M::Pooled, {"pool-sides", "scaler", 2}},
"""

TRACES = "probe-frame,probe-late,probe-side"
NAMES = TRACES + ",probe-pool"


def exchange():
    # Reuse the two RGB24 frames, clock and protocol envelopes.
    for line in Path("tests/fixtures/fipc34.golden").read_text().splitlines():
        if " READY " in line:
            yield line.replace("metrics=", "metrics=" + NAMES + ",").replace(" qcs=", " qcs=" + TRACES + ",")
        elif " BEGIN " in line:
            yield line.replace("psnr,xpsnr", NAMES).replace("nr-sides=none", "nr-sides=both")
        elif " ACCEPT " in line:
            yield ("< FIPC/3 LOADED id=1 metric=probe-pool device=cpu warm=no fallback=none "
                   f"revision={'a'*40} checkpoint={'b'*64} scaler={'c'*64} rss=512 allocated=0 reserved=0")
            yield line.replace("psnr,xpsnr", NAMES) + " probe-sides=both pool-sides=both"
        elif " SCORE " in line:
            index = line.split("index=")[1].split()[0]
            if "metric=xpsnr" in line:
                yield f"< FIPC/3 SCORE id=1 index={index} metric=probe-late value=6"
            else:
                yield f"< FIPC/3 SCORE id=1 index={index} metric=probe-frame value=6"
                for side in ("left", "right"):
                    yield f"< FIPC/3 SCORE id=1 index={index} metric=probe-side side={side} value=6"
        elif " SUMMARY " in line:
            metric = "probe-late" if "metric=xpsnr" in line else "probe-frame"
            yield summary(metric, "pair")
            if metric == "probe-late":
                for side in ("left", "right"):
                    yield summary("probe-side", side)
        elif " DONE " in line:
            yield ("< FIPC/3 POOLED id=1 metric=probe-pool side=left samples=2 value=5 reason=none "
                   "rss=2048 allocated=512 reserved=1024")
            yield ("< FIPC/3 POOLED id=1 metric=probe-pool side=right samples=2 value=none reason=out-of-memory "
                   "rss=0 allocated=0 reserved=0")
            yield line.replace("status=ok", "status=partial")
        else:
            yield line


def summary(metric, side):
    return (f"< FIPC/3 SUMMARY id=1 metric={metric} side={side} samples=2 excluded=0 value=6 raw=none "
            "reason=none minimum=6 worst-index=0 qcs=60 qcs-reason=none lower=0 upper=10")


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    shutil.copytree("third_party/pixvqa", root / "pixvqa")
    header = root / "pixvqa/fipc_sequence.hpp"
    start = "static constexpr M metrics[] = {"
    header.write_text(header.read_text().replace(start, start + ROWS))

    client = root / ("client.exe" if os.name == "nt" else "client")
    subprocess.run([*sys.argv[1:], "-iquote", root, "-o", client], check=True)

    fixture = root / "tests/fixtures/fipc34.golden"
    fixture.parent.mkdir(parents=True)
    fixture.write_text("\n".join(exchange()) + "\n")
    subprocess.run([client, "--export-case", "extension"], cwd=root, check=True, timeout=15)

    report = read_pair(next(root.glob("*.json")))
    assert report["job"]["status"] == "partial"
    summaries = report["summaries"]
    assert [(s["metric"], s["side"]) for s in summaries] == [
        ("probe-frame", "pair"), ("probe-late", "pair"), ("probe-side", "left"), ("probe-side", "right"),
        ("probe-pool", "left"), ("probe-pool", "right")]
    assert len(report["samples"]) == 8 and all(s["qcs"] == 60 for s in summaries[:4])
    assert summaries[4]["value"] == 5 and summaries[5]["reason"] == "out-of-memory"
    model = report["models"]["probe-pool"]
    assert model["scaler_sha256"] == "c"*64
    assert (model["peak_rss_bytes"], model["peak_allocated_bytes"], model["peak_reserved_bytes"]) == (2048, 512, 1024)
    print("PASS contract-only frame, deferred, independent and pooled metrics")
