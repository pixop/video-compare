# PixVQA report files

To compare HDR VMAF against the reference on the left and estimate CVQA-HDR-NR
on both sides, use a [configured PixVQA worker](PIXVQA_IPC.md) and run

```sh
video-compare --hdr --metrics vmaf,cvqa-hdr-nr \
  --metrics-options roi=full:duration=10:cvqa-interval=0.25:export=both \
  reference-hlg.mkv encode-pq.mkv
```

Press **Ctrl+M** to score the synchronized frame buffer or **Alt+M** for ten
seconds starting with the displayed pair. A timed capture can extend beyond
the buffer. Press **Space** if it is waiting for forward playback. Press
**M** for a single-frame estimate. The player writes a separate report for
each job, including jobs with unavailable metrics or a worker error. The
console prints each saved filename. Use `-v` for the job number.

Use `export=csv`, `export=json` or `export=both` in `--metrics-options`.
The default is `off`. Only the command line or an explicit `-o` profile may
enable writing. Select at least one PixVQA metric. Built-in frame scores
stay in the console. With `-v`, the two reports share a job number and
frame keys. Preloading, rejected shortcuts and cancelled jobs
produce no report.

## Finding a report

Files go in the current working directory. For example, the first two
requests above can produce the following files.

```text
reference-hlg_encode-pq_metrics_0001.csv
reference-hlg_encode-pq_metrics_0001.json
reference-hlg_encode-pq_metrics_0002.csv
reference-hlg_encode-pq_metrics_0002.json
```

The stem uses cleaned input basenames in visual order and the request
number. If a name is taken, both formats use the same available suffix
such as `_2`. Existing files are never replaced. Reports include input
basenames and diagnostic text, so check them before sharing.

Writing runs on the worker thread after scoring. Both temporary files
must close successfully before publication begins. Each final file appears
atomically. The pair is published one file at a time, so a crash or a
publication error can leave one valid file without its companion. Ignore
`.part` files from interrupted runs. A write error appears on the HUD and
in the console, alongside the computed scores. Pressing the active sequence
shortcut again cancels the job until publication begins.

## Schema version 2

Use a UTF-8 JSON or CSV reader. JSON has a top-level `schema_version` of
`2`. CSV has a header and repeats `schema_version`, `export_id`, `job_id`,
`mode` and `job_status` on every record. `export_id` is the filename stem
shared by both files. `job_id` counts requests within a player session.

| JSON | CSV `record` | Contents |
|---|---|---|
| `job` | `job` | Player version, mode, status, failure message, coverage, media clock, start position, source mapping, canvas and paired crop |
| `options` | `options` | Selected presets and expanded metrics, requested device, threads, preload, duration, NR sides, region, QCS settings and output format |
| `worker` | `worker` | Protocol, build and worker version when connected |
| `settings` | `settings` | Selected worker settings, including defaults, keyed by their command-line names |
| `inputs.left`, `inputs.right` | `input` with `side` | Original source and dimensions, first key, transfer, color tags, depth, gain, reference levels, active picture and independent crop |
| `models` keyed by metric | `model` with `metric` | Model identity, asset digests, device and conversion or inference details reported by the worker |
| `sampling` keyed by metric | `sampling` with `metric` | Schedule for each accepted sequence metric |
| `timeline[]` | `pair` | One row per comparison position, including positions without a sampled score |
| `summaries[]` | `summary` | One row per metric and side with score, pooling, sample counts, minimum, QCS and reasons |
| `samples[]` | `sample` | Individual measurements or indexed failures, each with its original pair timing and keys |

The first seven groups use one CSV row per `field` and `data` value.
The last three use named columns matching the JSON keys. An empty numeric
cell corresponds to JSON `null`. A CSV text cell beginning with `=`,
`+`, `-`, `@`, a tab, a line break or a literal apostrophe receives one
leading apostrophe for spreadsheet safety. Remove one such prefix from
text when comparing to JSON. Signed numeric columns retain their sign.

### Timing, regions and coverage

* `mode` is `frame`, `buffer` or `capture`. `index` is zero-based, relative
  to that job. Use it to join samples to the timeline. Two comparisons
  can share a held source frame. Delayed VMAF scores keep the index of
  the pair they measure.
* Times ending in `_us` are microseconds. `pts_us` is comparison time.
  `left_pts_us` and `right_pts_us` are the timestamps on the aligned input
  frames. `shift_us` records the alignment offset. Frame keys include
  timestamp and filter generation. All come from the captured comparison
  even if the player subsequently moves. Unknown timing fields are null.
* `width` and `height` in `job` describe the comparison canvas. Coordinates
  are canvas pixels. `inputs` identifies visual sides with `source` values
  such as `left` and `right-2` after swaps. `reference`, `test` and
  `roi_*` apply to paired requests. For NR use each input's `nr_roi`,
  encoded as `x:y:width:height`.
* `job.status` is `complete`, `partial`, `unavailable` or `failed`. Read
  `job.error` for a terminal failure. A partial job can have valid results
  and a skipped metric, an incomplete trace, or an early end of file.
  A job can be `complete` even when QCS is unavailable. Check `qcs_status`
  and `qcs_reason` in each summary.
  `coverage` describes the window separately. `partial-eof` marks a
  shortened capture. Compare `requested_s` with `span_us`, including the
  last frame duration. `pairs` counts timeline entries. `submitted_pairs`
  and `processed_pairs` distinguish queued and acknowledged work.
* `settings["vmaf-distance"]` and `settings["cvvdp-display"]` record the requested
  settings, including `auto`. See `models.vmaf.id` and `models.cvvdp.display`
  for the resolved choices. ColorVideoVDP also records the revision, device,
  fallback and whether each side was converted from HLG to PQ.
* `models.hdr-chipqa` records the extractor revision, scaler and SVR hashes,
  `experimental_hlg` and `warm`. The latter is true when all scored sides
  reused loaded workers. Check each side's `effective_transfer` for HLG.
* For HDR VMAF check `models.vmaf.id`, `sha256`, `color_ref`, `color_dist`
  and the two `hlg_to_pq_*` flags. CVQA includes checkpoint and profile
  digests. Cross-check each input's original `transfer` with the score's
  `effective_transfer`. HLG uses the recorded peak and system gamma for its
  PQ rendering. These scores are independent of the display preview.

### Reading scores

`side` is `pair`, `left` or `right`. Group by `export_id`, `metric` and
`side`. A finite score has `status=ok`. A perfect PSNR or XPSNR can have
`status=positive-infinity`. It has an empty value and contributes 100%
to QCS. A failed or skipped score has `status=unavailable` and a `reason`.
An indexed failure counts toward `excluded`. Numeric values retain the
worker's precision. `minimum_status` and `qcs_status` describe those
fields independently. `worst_pts_us` is the comparison time of the first
worst sample. When `lower_is_better` is true this is the first maximum.
Each summary supplies the metric's `label`, optional `unit`, scoring
`input`, `effective_transfer` and `experimental` flag. Keep the original
metric and side as keys. Different workers can provide additional metrics
or model properties.

* Frame scores and single-frame estimates have neither a temporal minimum
  nor QCS. VMAF on a single frame has a different motion context from a
  sequence.
* For a sequence, VMAF reports the mean of per-frame scores. PSNR pools
  mean squared error before converting to decibels. See the [pooling
  rules](PIXVQA_IPC.md#how-to-read-qcs) for other paired metrics.
* CAMBI measures banding on each selected side. `effective_transfer` is
  `pq` for PQ and rendered HLG, or `bt1886` for SDR. A sequence reports
  the mean and numerical minimum. Use `worst_index` to find the first
  **maximum** in `samples`. `models.cambi` records the extractor build,
  luma depth and `lower_is_better=true`. QCS is `not-applicable`.
* ColorVideoVDP reports JOD. Sequence samples have `kind=jod-equivalent`
  and support QCS. The summary uses `pooling=cvvdp-jod` and comes from
  the model's temporal pooling. Use the summary for the video score.
* HDR-ChipQA has `kind=pooled-only` and `pooling=sequence-regression`.
  It supplies one unbounded score for each accepted side, with no sample
  rows, minimum or QCS. `models.hdr-chipqa.experimental_hlg` is true if
  at least one successful score used HLG. Check `effective_transfer`
  on each summary to identify the side.
* CVQA reports `kind=sampled`. Read `sampling["cvqa-hdr-nr"]` for the
  interval and midpoint offset. At 30 fps and `cvqa-interval=0.25`,
  indices are 4, 12, 20 and so on. The pooled `value` is calibrated once
  from the mean `raw` prediction. QCS uses the calibrated `value` of each
  individual midpoint on that side.
* A pooled CVQA summary also carries `estimated_mos` (1–5),
  `mos_height` (that side's source height before canvas scaling),
  `mos_method` (`anchor`, `interpolated` or `extrapolated`),
  `mos_version` and `mos_reason`. At heights 1080 and 2160 the mapping
  uses the original anchors. Other heights are experimental. The
  effective transfer for rendered HLG is PQ. Read `inputs[side].transfer`
  for the original signal. A failed pool or unavailable mapping leaves
  the estimate null. A skipped metric keeps its own `reason`.
* SimpleVQA has `kind=window`. Each `value` is the
  actual regression prediction at the window's starting `index`.
  `duration_us` still describes the starting pair. The summary records
  the FP32 mean, sample count, earliest minimum and QCS over at least
  two complete windows. A single estimate has no QCS. See the [SDR
  example](PIXVQA_IPC.md#xpsnr-and-simplevqa) for a 64-frame comparison.

For a [side-by-side comparison](PIXVQA_IPC.md#comparing-cvqa-estimated-mos-with-simplevqa),
match successful summaries by `export_id` and visual `side`. Read
`estimated_mos` from `cvqa-hdr-nr` and `value` from `simplevqa`.
Both are model predictions with different scales and training.
Keep using CVQA's original `value` for its QCS and quality thresholds.

### Settings and sampling

`settings` stores the values sent to the worker or its defaults as
strings. For example, `settings["simplevqa-step"]` is `"32"` or
`"native"`. Model properties under `models` retain their reported types.
Property names use underscores in the report.

Read `sampling[metric]` for the resolved plan. `strategy` names the
sampling method. A trace uses `index = i * step + offset` for each
complete interval `i` starting at zero. `minimum` counts the intervals
needed for a score, `intervals` counts complete steps and `tail_frames`
counts remaining pairs. `spacing_s` uses the nominal clock. Read the
timeline for exact timestamps. Skipped metrics have no plan.

For SimpleVQA, `window` gives the motion input length. The default
`fixed` mode uses a step of 32 frames at any rate. In `native` mode
a motion window may overlap another interval or extend into a partial
tail. A pooled-only metric has no individual sample rows.

`options.qcs` is the configured preference. `qcs_enabled` records the
sequence request sent to the worker. `qcs_ranges` contains any overrides
in the protocol's `metric:lower:upper` form. Use each summary's
`qcs_lower` and `qcs_upper` for the actual bounds, including defaults.

### Recompute QCS from a CSV file

The following Python 3 example checks every reported QCS in a file.
A partial job can still have a valid QCS for another metric or side.

```python
import csv
import math
import sys

with open(sys.argv[1], encoding="utf-8", newline="") as stream:
    rows = list(csv.DictReader(stream))

for summary in rows:
    if summary["record"] != "summary" or summary["qcs_status"] != "ok":
        continue
    lo = float(summary["qcs_lower"])
    hi = float(summary["qcs_upper"])
    contributions = []
    for row in rows:
        if row["record"] != "sample" or row["status"] == "unavailable":
            continue
        if any(row[k] != summary[k] for k in ("export_id", "metric", "side")):
            continue
        score = math.inf if row["status"] == "positive-infinity" else float(row["value"])
        contributions.append(min(1, max(0, (score - lo) / (hi - lo))))
    assert len(contributions) == int(summary["samples"])
    qcs = 100 * math.fsum(contributions) / len(contributions)
    assert abs(qcs - float(summary["qcs"])) < 1e-9
    print(summary["metric"], summary["side"], qcs)
```
