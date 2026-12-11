# HDR luminance histogram CPU benchmark

Measurements below are from this worktree, parent `5c0f8d339977b377f3b48301229cbf1bdb82d496`, built before the orchestrator commit. The speedup denominator is `accumulate_pane_histogram_serial_row_scan` in that binary: the extracted production row scan from `accumulate_pane_histogram_optimized` at `1e06dac45cc9ebd7d0b8a3c8ef73bb2e0fb96e0a`. A second checkout of that SHA was not built. Bin arrays were equal before each timing line was printed.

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

Scope panes are 512×256. F1 is histogram only. F1+F3 builds the waveform bitmap, then the histogram, and starts a job every 250 ms unless the previous job is still running. Each window is 3000 ms after one uncounted warmup pair and one uncounted scope job. Repeats alternate serial then parallel. `pairs/s` uses the measured window length, including the in-flight job after the stop flag.

| Transfer | Mode | Repeat | Histogram | Staging pairs/s | Staging p95 µs | Scope jobs | Histogram median µs | Histogram spread µs |
|----------|------|--------|-----------|-----------------|----------------|------------|---------------------|---------------------|
| PQ | F1 | 0 | serial | 192.0 | 5623 | 12 | 195506 | 35651 |
| PQ | F1 | 0 | parallel | 185.7 | 6628 | 12 | 65376 | 17750 |
| PQ | F1 | 1 | serial | 181.5 | 7113 | 12 | 207269 | 109325 |
| PQ | F1 | 1 | parallel | 191.4 | 5863 | 12 | 64929 | 11469 |
| PQ | F1+F3 | 0 | serial | 167.3 | 7098 | 10 | 206265 | 110890 |
| PQ | F1+F3 | 0 | parallel | 179.6 | 6404 | 12 | 62402 | 10477 |
| PQ | F1+F3 | 1 | serial | 182.4 | 5927 | 10 | 214635 | 21720 |
| PQ | F1+F3 | 1 | parallel | 169.9 | 7654 | 12 | 69464 | 38641 |
| HLG | F1 | 0 | serial | 73.8 | 14273 | 10 | 320969 | 107977 |
| HLG | F1 | 0 | parallel | 69.8 | 16500 | 12 | 109202 | 18862 |
| HLG | F1 | 1 | serial | 67.7 | 14469 | 9 | 360558 | 149202 |
| HLG | F1 | 1 | parallel | 70.5 | 16211 | 12 | 108791 | 25191 |
| HLG | F1+F3 | 0 | serial | 65.8 | 15184 | 7 | 355894 | 186686 |
| HLG | F1+F3 | 0 | parallel | 67.6 | 16897 | 12 | 109324 | 19958 |
| HLG | F1+F3 | 1 | serial | 68.3 | 14281 | 7 | 347775 | 157841 |
| HLG | F1+F3 | 1 | parallel | 69.0 | 16098 | 12 | 107959 | 17847 |
| SDR | F1 | 0 | serial | 266.1 | 3914 | 8 | 409454 | 180338 |
| SDR | F1 | 0 | parallel | 279.1 | 3922 | 12 | 118593 | 17881 |
| SDR | F1 | 1 | serial | 253.0 | 4244 | 8 | 424882 | 240553 |
| SDR | F1 | 1 | parallel | 272.5 | 3954 | 13 | 118448 | 68646 |
| SDR | F1+F3 | 0 | serial | 262.3 | 4075 | 4 | 438570 | 141278 |
| SDR | F1+F3 | 0 | parallel | 233.0 | 4406 | 7 | 120293 | 68624 |
| SDR | F1+F3 | 1 | serial | 241.1 | 4460 | 4 | 399014 | 31902 |
| SDR | F1+F3 | 1 | parallel | 228.6 | 4449 | 7 | 119246 | 71822 |

The shipping cap stays at 4. Histogram median latency stays well below the matching serial run in every window. Staging throughput stays inside the serial repeat spread except SDR F1+F3, where parallel is about 5–11% below that window’s serial run while completing 7 scope jobs instead of 4. HLG staging p95 is repeatably about 2 ms higher (16.2–16.9 ms versus 14.3–15.2 ms) with no throughput drop. Those two cases are the slow ones; they are not large enough to lower the cap or the 128-row / 512×512 cutoffs.
