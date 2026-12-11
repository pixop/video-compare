# HDR luminance histogram CPU benchmark

Record measurements on the **exact candidate git SHA** after a full build. Link this file from the PR body.

## Command (after `make` / `make check`)

```bash
SHA=$(git rev-parse HEAD)
make tests/test_hdr_luminance_histogram SDL3_PREFIX=/tmp/video-compare-sdl3-prefix
./tests/test_hdr_luminance_histogram --benchmark
./tests/test_hdr_luminance_histogram --contention
```

`--benchmark` times **both panes** at 1920×1080 and 3840×2160 for PQ, HLG, and BT.709 SDR on a deterministic RGB48 pattern, with warmup (2) and median of five runs. It compares:

- **baseline:** `accumulate_pane_histogram_serial_row_scan` (pre-parallel production row visitor)
- **candidate:** `accumulate_pane_histogram_optimized` (RowWorkers static slices, cap 4, ≤ half hardware threads, small-ROI serial fallback)

Bin equality is checked before printing timings. Frame fill and LUT warmup are outside the timed interval.

## Report fields

- git SHA, CPU model, compiler and `OPTFLAGS`
- Deterministic fill pattern and ROI (full frame unless noted)
- Warmup iterations, timed iterations, median and spread (µs) for **both** panes at 1080p and 4K per transfer
- Measured speedup (serial_median / parallel_median); no fixed factor is promised
- Note whether conversion batches vectorize under the reported compiler flags; bin scatter stays scalar

## Measured locally (optimization worktree, uncommitted atop `1e06dac`)

- CPU: Intel Core i7-13700K (24 threads)
- Compiler: g++ 13.3.0, `OPTFLAGS=-Ofast`, `SDL3_PREFIX=/tmp/video-compare-sdl3-prefix`
- Fill: full-frame RGB48, both panes, `nits = 5 + (x*7 + y*11 + seed) % 950` then `pq_sample` (PQ code). The same codes are decoded as PQ, HLG, or BT.709 according to the frame transfer (decoder stress, not transfer-accurate HLG/SDR encode).
- Warmup 2, timed 5, spread = max−min of the five samples. All bin arrays matched before each line was printed.
- Default parallel policy: up to **4** workers, at most **half** reported hardware threads (12→4 here), serial when ROI &lt; 128 rows or &lt; 512×512 pixels.

| Size | Transfer | Serial median µs | Serial spread µs | Parallel median µs | Parallel spread µs | Speedup |
|------|----------|------------------|------------------|--------------------|--------------------|---------|
| 1920×1080 | PQ | 35593 | 969 | 9734 | 1524 | 3.66× |
| 1920×1080 | HLG | 55369 | 1828 | 14250 | 218 | 3.89× |
| 1920×1080 | SDR | 53060 | 950 | 13992 | 845 | 3.79× |
| 3840×2160 | PQ | 143016 | 3284 | 36435 | 1329 | 3.93× |
| 3840×2160 | HLG | 218493 | 3695 | 56243 | 910 | 3.88× |
| 3840×2160 | SDR | 209971 | 5337 | 54077 | 5517 | 3.88× |

Linux CI agents may lack SDL3 dev packages for a full app build; hosted `build-linux` / `integration-linux` jobs are the authoritative compile gate for merge.

## CPU contention (same host, uncommitted atop `0319def`)

`--contention` times two full-frame 3840×2160 PQ panes with the shipping policy (`accumulate_pane_histogram_optimized`) against the serial row scan. Bins are compared before timing. Background threads stream a second 4K-sized `uint16` buffer for the whole sample. Warmup 2, timed 5. `hc=24`.

| Load | Parallel median µs | Parallel spread µs | Serial median µs | Serial spread µs |
|------|--------------------|--------------------|------------------|------------------|
| Idle | 37172 | 2410 | 145297 | 1913 |
| 12 background threads | 73754 | 5248 | 146660 | 1573 |
| 24 background threads | 191132 | 48279 | 402393 | 233499 |

Half the machine busy still leaves the 4-worker scan about 2.0× faster than serial (73.8 ms vs 146.7 ms). Pinning all 24 threads makes both paths slow and noisy; parallel stays faster (191 ms vs 402 ms) but the spread is tens of milliseconds. The worker cap was left at 4. This is CPU contention, not frame pacing.

## Playback comparison

Not measured. This Linux host cannot present HDR (`src/hdr_output.cpp` requires Metal or D3D11). No F1 or F1+F3 dropped-frame or present-interval numbers are claimed. `integration-windows` was already reported failed and was not re-run from this host.