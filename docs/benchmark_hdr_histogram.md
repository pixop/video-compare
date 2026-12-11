# HDR luminance histogram CPU benchmark

The standalone speedup table is from this worktree at parent `5c0f8d339977b377f3b48301229cbf1bdb82d496`, built before the orchestrator commit. That path is unchanged, so those numbers were not remeasured. The speedup denominator is `accumulate_pane_histogram_serial_row_scan` in that binary: the extracted production row scan from `accumulate_pane_histogram_optimized` at `1e06dac45cc9ebd7d0b8a3c8ef73bb2e0fb96e0a`. A second checkout of that SHA was not built. Bin arrays were equal before each timing line was printed.

The contention table was remeasured from `2507382dc180158532ec6ba3adab9f1b8c52cd4b` plus the staging-interval timer in this change, with the same host, compiler, and flags. `pairs/s` uses wall time from the start of the first counted staging pair through the end of the last counted pair. That includes the in-flight pair after the stop flag and excludes scope-thread join and pool release.

## Command

```bash
make tests/test_hdr_luminance_histogram SDL3_PREFIX=/tmp/video-compare-sdl3-prefix
./tests/test_hdr_luminance_histogram --benchmark
./tests/test_hdr_luminance_histogram --contention
```

`--benchmark` times both panes, including dispatch and reduction. Warmup 2, timed 5, spread = max−min. `--contention` is separate and is not part of the speedup table.

## Host

- CPU: Intel Core i7-13700K (24 threads)
- Compiler: g++ 13.3.0, `OPTFLAGS=-Ofast`, `SDL3_PREFIX=/tmp/video-compare-sdl3-prefix`
- Shipping pool: min(4, hardware_threads/2) = 4 on this host
- Scene: five horizontal bands (shadow, midtone, highlight, peak, black/peak stripes), unbalanced RGB. Left seed 1, right seed 2. Full-frame ROI.
- PQ: `pow(relative, 2.2) * 4000` nits through `linear_nits_to_pq_signal`, peak stripe at 10,000 nits
- HLG: BT.2100 inverse OETF of the same relative scene light
- BT.709: inverse gamma 2.4, default 100-nit SDR white
- HLG dot-product batches stay as they were. Bin scatter stays scalar. No new floating-point flags.

| Size | Transfer | Serial median µs | Serial spread µs | Parallel median µs | Parallel spread µs | Speedup |
|------|----------|------------------|------------------|--------------------|--------------------|---------|
| 1920×1080 | PQ | 33749 | 755 | 9118 | 219 | 3.70× |
| 1920×1080 | HLG | 48659 | 1135 | 12839 | 157 | 3.79× |
| 1920×1080 | SDR | 51602 | 2472 | 13626 | 1071 | 3.79× |
| 3840×2160 | PQ | 128683 | 2888 | 35540 | 3946 | 3.62× |
| 3840×2160 | HLG | 191304 | 1031 | 49766 | 4865 | 3.84× |
| 3840×2160 | SDR | 203796 | 7725 | 52028 | 777 | 3.92× |

No full-frame case was slower than serial. Clipped PQ ROIs on the 3840×2160 frame: 3840×127 and 2047×128 stayed on the caller (0 slots); 2048×128 dispatched 4 slots. Outputs matched the serial scan in each case.

## Playback contention

No HDR display. Two 3840×2160 panes are staged through `hdr_native_fp16_upload::stage_region` (full-frame scRGB, one warmed buffer, SDR LUT selected per transfer) on a separate `RowWorkers` pool of 24, the display default. The scope thread uses the histogram pool, not the upload pool.

Scope panes are 512×256. F1 is histogram only. F1+F3 builds the waveform bitmap, then the histogram, and starts a job every 250 ms unless the previous job is still running. Each window runs 3000 ms after one uncounted warmup pair and one uncounted scope job. Repeats alternate serial then parallel. Counted elapsed time on this run was 3,000,117–3,012,848 µs.

| Transfer | Mode | Repeat | Histogram | Staging pairs/s | Staging p95 µs | Scope jobs | Histogram median µs | Histogram spread µs |
|----------|------|--------|-----------|-----------------|----------------|------------|---------------------|---------------------|
| PQ | F1 | 0 | serial | 194.2 | 5533 | 12 | 196160 | 24478 |
| PQ | F1 | 0 | parallel | 189.9 | 5938 | 12 | 62352 | 9626 |
| PQ | F1 | 1 | serial | 190.2 | 5618 | 12 | 203872 | 41076 |
| PQ | F1 | 1 | parallel | 189.9 | 5922 | 12 | 62469 | 10324 |
| PQ | F1+F3 | 0 | serial | 177.5 | 7064 | 10 | 204843 | 103567 |
| PQ | F1+F3 | 0 | parallel | 186.5 | 6021 | 12 | 63043 | 5898 |
| PQ | F1+F3 | 1 | serial | 176.1 | 7072 | 10 | 211049 | 103549 |
| PQ | F1+F3 | 1 | parallel | 185.6 | 6046 | 12 | 64481 | 11387 |
| HLG | F1 | 0 | serial | 78.1 | 14155 | 9 | 340486 | 62936 |
| HLG | F1 | 0 | parallel | 71.0 | 15956 | 12 | 114664 | 17322 |
| HLG | F1 | 1 | serial | 71.7 | 14471 | 9 | 367347 | 130672 |
| HLG | F1 | 1 | parallel | 71.7 | 15922 | 12 | 111270 | 21499 |
| HLG | F1+F3 | 0 | serial | 71.7 | 14344 | 7 | 343283 | 190763 |
| HLG | F1+F3 | 0 | parallel | 69.4 | 15949 | 12 | 113002 | 18983 |
| HLG | F1+F3 | 1 | serial | 71.6 | 14459 | 7 | 377669 | 228040 |
| HLG | F1+F3 | 1 | parallel | 69.6 | 16024 | 12 | 111361 | 34848 |
| SDR | F1 | 0 | serial | 278.1 | 3939 | 8 | 420127 | 156130 |
| SDR | F1 | 0 | parallel | 280.7 | 3900 | 13 | 125995 | 64036 |
| SDR | F1 | 1 | serial | 280.1 | 3927 | 8 | 413378 | 191156 |
| SDR | F1 | 1 | parallel | 280.9 | 3900 | 12 | 126132 | 13244 |
| SDR | F1+F3 | 0 | serial | 279.0 | 3918 | 4 | 401637 | 76002 |
| SDR | F1+F3 | 0 | parallel | 271.8 | 4105 | 6 | 125020 | 16280 |
| SDR | F1+F3 | 1 | serial | 250.0 | 4423 | 4 | 427359 | 105590 |
| SDR | F1+F3 | 1 | parallel | 243.2 | 4525 | 6 | 129041 | 40362 |

The shipping cap stays at 4. Histogram median latency stays well below the matching serial run in every window. PQ and SDR F1 staging throughput stay within about 2% of the paired serial window, and PQ F1+F3 is higher in parallel. HLG F1 parallel matches the lower serial repeat (71.0 and 71.7 versus serial 78.1 and 71.7). HLG F1+F3 parallel is about 3% below serial on both repeats, and its staging p95 stays about 1.6–1.7 ms higher (15.9–16.0 ms versus 14.3–14.5 ms). SDR F1+F3 parallel is 2.6% and 2.7% below the paired serial window (271.8 versus 279.0, 243.2 versus 250.0), inside that mode’s serial repeat spread of 279.0 to 250.0. Those are the slow cases. They are not large enough to lower the cap or the 128-row / 512×512 cutoffs.
