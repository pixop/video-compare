"""Add metrics at runtime to an already built player and replay a mixed buffer."""

from pathlib import Path
import subprocess
import sys
import tempfile

from check_metrics_exports import read_pair


NAMES = "probe-frame,probe-late,probe-side,probe-pool"


def catalog():
    for name, label, delivery, flags in (
        ("probe-frame", "Frame", "live", "sdr,hdr"),
        ("probe-late", "Late", "deferred", "sdr,hdr,sequence,featured"),
        ("probe-side", "Side", "live", "sdr,hdr,side"),
        ("probe-pool", "Pool", "pooled", "sdr,hdr,side,sequence"),
    ):
        pooled = delivery == "pooled"
        unit = "JOD" if delivery == "deferred" else "none"
        kind = "pooled-only" if pooled else "per-frame"
        bounds = "lower=none upper=none" if pooled else "lower=0 upper=10"
        yield (f"< FIPC/3 METRIC name={name} label={label} brief={label} unit={unit} decimals=2 "
               f"kind={kind} pooling=mean delivery={delivery} model={'cpu' if pooled else 'none'} "
               f"flags={flags} {bounds} min=0 max=10")
    yield f"< FIPC/3 PRESET name=probes sdr={NAMES} hdr={NAMES} help=Run_all_probes"
    yield "< FIPC/3 OPTION name=probe-mode metric=probe-late type=choice default=quick choices=quick,full help=Accuracy"


def sparse():
    # A worker can accept only one side and ask for pixels just once.
    # This metric caps the pooled result at 10 even for a perfect sample.
    for line in Path("tests/fixtures/fipc35.golden").read_text().splitlines():
        if line.startswith("#"):
            continue
        op = line.split()[2]
        if op in ("READY", "DESCRIBE", "END", "QUIT"):
            yield line
        elif op == "ENDINFO":
            yield ("< FIPC/3 METRIC name=probe-sparse label=Sparse brief=Sparse unit=none decimals=2 "
                   "kind=sampled pooling=capped-mean delivery=live model=none flags=sdr,side,perfect lower=none upper=none min=0 max=10")
            yield "< FIPC/3 PRESET name=probes sdr=probe-sparse hdr=probe-sparse help=Run_sparse_probe"
            yield "< FIPC/3 OPTION name=probe-mode metric=probe-sparse type=choice default=quick choices=quick,full help=Accuracy"
            yield line
        elif op == "BEGIN":
            yield line.replace("psnr,xpsnr", "probe-sparse").replace("nr-sides=none qcs=on", "nr-sides=both opt-probe-mode=full qcs=off")
            yield "< FIPC/3 SKIP id=1 metric=probe-sparse side=left reason=unsupported hint=none retry=none"
            yield ("< FIPC/3 PLAN id=1 metric=probe-sparse side=right input=rgb effective=bt709 "
                   "experimental=no sampling=stride step=2 offset=1 minimum=1 window=0")
            yield "< FIPC/3 ACCEPT id=1 next=none"
        elif op == "FRAME":
            if "index=0" in line:
                yield line.replace("bytes=12", "bytes=0")
                yield "< FIPC/3 ACK id=1 index=0 next=right"
            else:
                yield line.replace("left-bytes=12", "left-bytes=0")
                yield "# " + "00"*12
                yield "< FIPC/3 SCORE id=1 index=1 metric=probe-sparse side=right value=inf"
                yield "< FIPC/3 ACK id=1 index=1 next=none"
        elif op == "DONE":
            yield ("< FIPC/3 SUMMARY id=1 metric=probe-sparse side=right samples=1 excluded=0 value=10 raw=none reason=none "
                   "minimum=inf worst-index=1 qcs=none qcs-reason=not-applicable lower=none upper=none")
            yield line.replace("status=ok", "status=partial")


def exchange():
    # Keep the reference timeline, pixel bytes and acknowledgements.
    for line in Path("tests/fixtures/fipc35.golden").read_text().splitlines():
        if line.startswith(("< FIPC/3 METRIC ", "< FIPC/3 PRESET ", "< FIPC/3 OPTION ", "< FIPC/3 PLAN ")):
            continue
        if " ENDINFO" in line:
            yield from catalog()
            yield line
        elif " BEGIN " in line:
            yield line.replace("psnr,xpsnr", NAMES).replace("nr-sides=none", "nr-sides=both opt-probe-mode=full")
        elif " ACCEPT " in line:
            yield ("< FIPC/3 MODEL id=1 metric=probe-pool device=cpu warm=no fallback=none "
                   f"revision={'a'*40} hash-checkpoint={'b'*64} hash-scaler-sha256={'c'*64} "
                   "bool-active=yes uint-depth=10 real-scale=1.5 text-id=demo rss=512 allocated=0 reserved=0")
            for name in NAMES.split(","):
                for side in (("left", "right") if name in ("probe-side", "probe-pool") else ("pair",)):
                    yield (f"< FIPC/3 PLAN id=1 metric={name} side={side} input=rgb effective=bt709 "
                           "experimental=no sampling=frame step=1 offset=0 minimum=1 window=0")
            yield line.replace("next=none", "next=both")
        elif " ACK " in line and "index=0" in line:
            yield line.replace("next=none", "next=both")
        elif " SCORE " in line:
            index = line.split("index=")[1].split()[0]
            if "metric=xpsnr" in line:
                yield f"< FIPC/3 SCORE id=1 index={index} metric=probe-late side=pair value=6"
            else:
                yield f"< FIPC/3 SCORE id=1 index={index} metric=probe-frame side=pair value=6"
                for side in ("left", "right"):
                    yield f"< FIPC/3 SCORE id=1 index={index} metric=probe-side side={side} value=6"
        elif " SUMMARY " in line:
            metric = "probe-late" if "metric=xpsnr" in line else "probe-frame"
            yield summary(metric, "pair")
            if metric == "probe-late":
                for side in ("left", "right"):
                    yield summary("probe-side", side)
        elif " DONE " in line:
            for side in ("left", "right"):
                status = "value=5 reason=none" if side == "left" else "value=none reason=out-of-memory"
                counters = "rss=2048 allocated=512 reserved=1024" if side == "left" else "rss=0 allocated=0 reserved=0"
                yield (f"< FIPC/3 SUMMARY id=1 metric=probe-pool side={side} samples=0 excluded=0 {status} raw=none "
                       f"minimum=none worst-index=none qcs=none qcs-reason=not-applicable lower=none upper=none {counters}")
            yield line.replace("status=ok", "status=partial")
        else:
            yield line


def summary(metric, side):
    return (f"< FIPC/3 SUMMARY id=1 metric={metric} side={side} samples=2 excluded=0 value=6 raw=none "
            "reason=none minimum=6 worst-index=0 qcs=60 qcs-reason=none lower=0 upper=10")


def run(case, lines):
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        fixture = root / "tests/fixtures/fipc35.golden"
        fixture.parent.mkdir(parents=True)
        fixture.write_text("\n".join(lines) + "\n")
        subprocess.run([Path(sys.argv[1]).resolve(), "--export-case", case], cwd=root, check=True, timeout=15)
        return read_pair(next(root.glob("*.json")))


if __name__ == "__main__":
    report = run("sparse", sparse())
    assert report["job"]["status"] == "partial" and report["summaries"][0]["reason"] == "unsupported"
    assert report["sampling"]["probe-sparse"]["strategy"] == "stride"
    assert [(s["index"], s["side"]) for s in report["samples"]] == [(1, "right")]
    score = report["summaries"][1]
    assert score["minimum_status"] == "positive-infinity" and score["status"] == "ok" and score["value"] == 10
    print("PASS worker-selected sparse input with one accepted side")

    report = run("extension", exchange())
    assert report["job"]["status"] == "partial"
    assert report["settings"] == {"probe-mode": "full"}
    summaries = report["summaries"]
    assert [(s["metric"], s["side"]) for s in summaries] == [
        ("probe-frame", "pair"), ("probe-late", "pair"), ("probe-side", "left"), ("probe-side", "right"),
        ("probe-pool", "left"), ("probe-pool", "right")]
    assert len(report["samples"]) == 8 and all(s["qcs"] == 60 for s in summaries[:4])
    assert summaries[4]["value"] == 5 and summaries[5]["reason"] == "out-of-memory"
    model = report["models"]["probe-pool"]
    assert model["scaler_sha256"] == "c"*64 and model["active"] is True
    assert (model["id"], model["depth"], model["scale"]) == ("demo", 10, 1.5)
    assert (model["peak_rss_bytes"], model["peak_allocated_bytes"], model["peak_reserved_bytes"]) == (2048, 512, 1024)
    print("PASS runtime discovery of frame, deferred, independent and pooled metrics")
