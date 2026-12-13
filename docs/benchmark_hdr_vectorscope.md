# HDR BT.2020 vectorscope CPU benchmark

Measured on the worktree based on `426acf4eed23cefaa7ba8772d648e106e780863c` after the converter-fixture, playback, and harness edits in this change. No new commit SHA is claimed.

## Host and build

- Host: Linux 6.14.0-29-generic, 13th Gen Intel Core i7-13700K, 24 hardware threads (`hc=24`).
- Compiler: g++ (Ubuntu 13.3.0-6ubuntu2~24.04) 13.3.0, target x86_64.
- Shipping flags: `-g3 -Ofast -std=c++14` from the Makefile (`OPTFLAGS=-Ofast`).
- Workers: `effective_vectorscope_row_workers`, cap `min(4, hardware_concurrency/2)` = 4 on this host. Caller thread when `force_row_workers==1`, when rows `< 128`, or when pixels `< 512×512`.

## Commands

```bash
make tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention
g++ -Ofast -std=c++14 -D__STDC_CONSTANT_MACROS -Isrc -Ithird_party -I/usr/local/include \
  -I/home/jon/.local/share/pixop/pstack-deps/sdl3-3.4.20/include \
  -fopt-info-vec-optimized -c -o /tmp/hdr_vectorscope_vec.o src/hdr_vectorscope.cpp
```

`--benchmark` and `--contention` check bin equality before timing. Accumulation warmup is 2 and timed samples are 5; spread is max−min. Contention uses 3 repeats, a 3000 ms window, and a 250 ms scope cadence. `pairs_per_s` is concurrent FP16 `stage_region` throughput, not display FPS.

## Vectorization

`project_bt2020_cb_cr_batch` (`src/hdr_vectorscope.cpp:202`) is the regular RGB-to-Cb/Cr loop whose outputs are rounded into density bins. g++ reports `loop vectorized using 16 byte vectors`. Those 16-byte vectors are two doubles. `objdump -d` of the same `-Ofast` object shows `mulpd` inside `accumulate_row_range_optimized`, where the batch is inlined.

`increment_bins_from_indices` (`src/hdr_vectorscope.cpp:236`) is absent from the vectorization report and stays a scalar `++bins[index]` loop. The vectorized loop at `src/hdr_vectorscope.cpp:305` is the later bin reduction, not the projection. There are no allocations, locks, or atomics in the pixel loop.

## Paired accumulation

Both panes, full-frame ROI, clears, dispatch, and reduction included. Serial is `accumulate_pane_vectorscope_serial_row_scan`. Parallel and the worker sweep use the same optimized projection.

```
1920x1080 PQ serial_median_us=23285 serial_spread_us=1186 parallel_median_us=6431 parallel_spread_us=3558 speedup_x=3.62074
1920x1080 HLG serial_median_us=23135 serial_spread_us=2608 parallel_median_us=6355 parallel_spread_us=186 speedup_x=3.64044
1920x1080 chroma serial_median_us=23001 serial_spread_us=1112 parallel_median_us=6842 parallel_spread_us=191 speedup_x=3.36174
1920x1080 neutral_collision serial_median_us=24930 serial_spread_us=324 parallel_median_us=6892 parallel_spread_us=175 speedup_x=3.61724
3840x2160 PQ serial_median_us=93536 serial_spread_us=2162 parallel_median_us=24385 parallel_spread_us=836 speedup_x=3.8358
3840x2160 HLG serial_median_us=93962 serial_spread_us=3130 parallel_median_us=25511 parallel_spread_us=7087 speedup_x=3.6832
3840x2160 chroma serial_median_us=92689 serial_spread_us=1276 parallel_median_us=24990 parallel_spread_us=5011 speedup_x=3.70904
3840x2160 neutral_collision serial_median_us=100431 serial_spread_us=2637 parallel_median_us=25885 parallel_spread_us=717 speedup_x=3.87989
```

Same optimized loop, 3840×2160, forced worker counts 1–4:

```
workers PQ n=1 median_us=90509 spread_us=299
workers PQ n=2 median_us=46467 spread_us=495
workers PQ n=3 median_us=32870 spread_us=741
workers PQ n=4 median_us=25276 spread_us=1797
workers HLG n=1 median_us=90446 spread_us=274
workers HLG n=2 median_us=47708 spread_us=882
workers HLG n=3 median_us=32137 spread_us=1606
workers HLG n=4 median_us=24932 spread_us=355
workers chroma n=1 median_us=88591 spread_us=773
workers chroma n=2 median_us=46949 spread_us=421
workers chroma n=3 median_us=31334 spread_us=397
workers chroma n=4 median_us=24873 spread_us=588
workers neutral_collision n=1 median_us=96398 spread_us=1543
workers neutral_collision n=2 median_us=49919 spread_us=301
workers neutral_collision n=3 median_us=33509 spread_us=345
workers neutral_collision n=4 median_us=25242 spread_us=239
workers mixed_sdr_hdr n=1 median_us=430054 spread_us=3748
workers mixed_sdr_hdr n=2 median_us=219594 spread_us=1233
workers mixed_sdr_hdr n=3 median_us=146856 spread_us=421
workers mixed_sdr_hdr n=4 median_us=110762 spread_us=457
shipping_job mixed_sdr_hdr median_us=110909 spread_us=1078 shared_peak=1783888
```

Each step from 1 to 4 workers is larger than that row's spread on PQ, HLG, chroma, neutral, and mixed SDR/HDR. Four workers is about 1.30× the three-worker PQ time (32870 µs to 25276 µs) and about 1.84× the two-worker time. The cap stays at four.

Cutoff ROIs, shipping policy versus a forced four-worker run of the same optimized loop:

```
cutoff below_row_cutoff roi=3840x127 slots=0 serial_fallback=1 shipping_median_us=2563 shipping_spread_us=21 forced4_median_us=857 forced4_spread_us=48
cutoff below_pixel_cutoff roi=2047x128 slots=0 serial_fallback=1 shipping_median_us=1368 shipping_spread_us=26 forced4_median_us=492 forced4_spread_us=33
cutoff at_pixel_cutoff roi=2048x128 slots=4 serial_fallback=0 shipping_median_us=560 shipping_spread_us=81 forced4_median_us=441 forced4_spread_us=7
```

Forced four workers are faster below the gates, by about 1.7 ms and 0.9 ms. Both sides stay under 3 ms, with spreads of tens of microseconds. That difference does not move a 250 ms playback cadence, so the 128-row and 512×512 caller-thread gates stay.

## Staging contention

Full-frame 3840×2160 RGB48, `stage_region` on a warmed scRGB buffer, scope ROI full frame, scope panes 512×256, interval 250 ms, window 3000 ms, repeats 3. Shipping calls `compute_native_hdr_scope_job` (shared-peak pass included). `one_worker` uses the same optimized projection with `force_row_workers=1` plus the shared-peak pass. HLG skips the one-worker all-scopes mode. Ranges below are the three repeats.

| Case | Staging pairs/s | Scope jobs | Scope median µs |
| --- | ---: | ---: | ---: |
| PQ no scopes | 196.5–197.9 | 0 | 0 |
| PQ F1+F3 shipping | 172.1–190.6 | 12 | 148476–162471 |
| PQ F2 shipping | 177.5–193.4 | 12 | 47032–55033 |
| PQ F2 one worker | 178.6–179.4 | 12–13 | 178138–178834 |
| PQ F1+F2+F3 shipping | 170.6–171.5 | 12 | 219368–225005 |
| PQ F1+F2+F3 one worker | 172.4–175.2 | 9 | 329340–347192 |
| HLG no scopes | 76.3–77.2 | 0 | 0 |
| HLG F1+F3 shipping | 69.4–69.7 | 12–13 | 237230–239057 |
| HLG F2 shipping | 73.9–74.8 | 12–13 | 54280–55955 |
| HLG F2 one worker | 73.1–73.5 | 12–13 | 171341–189698 |
| HLG F1+F2+F3 shipping | 68.6–68.9 | 11 | 284930–293286 |
| mixed no scopes | 206.0–207.8 | 0 | 0 |
| mixed F1+F3 shipping | 196.6–198.4 | 9–10 | 312263–337024 |
| mixed F2 shipping | 194.5–195.6 | 12–13 | 216034–227664 |
| mixed F2 one worker | 199.9–201.5 | 4–5 | 727546–790500 |
| mixed F1+F2+F3 shipping | 193.2–196.2 | 6 | 560868–593030 |
| mixed F1+F2+F3 one worker | 194.8–200.2 | 3 | 1023092–1063980 |
| neutral F2 shipping | 176.2–176.8 | 12–13 | 54190–55488 |
| neutral F2 one worker | 173.9–174.4 | 12 | 182852–185212 |

PQ F2 shipping stays inside the cadence (12 jobs, about 47–55 ms). One worker also finishes PQ F2 inside 250 ms, near 179 ms, and the staging rate overlaps the shipping repeats. The worker cap is set by the all-scopes and mixed cases: PQ F1+F2+F3 shipping keeps 12 jobs at 219–225 ms, while one worker drops to 9 jobs at 329–347 ms. Mixed F2 shipping keeps 12–13 jobs at 216–228 ms; one worker falls to 4–5 jobs at 728–791 ms. Neutral collision shows the same split (about 55 ms versus 183 ms) with 12 jobs either way.

HLG staging is already about 77 pairs/s with no scopes. HLG F1+F3 is about 238 ms, so F1+F2+F3 at about 285–293 ms completes 11 jobs and misses one cadence slot. Four F2 workers keep the F2 portion near 55 ms; the overrun is the sequential luminance work plus that F2 portion, and the cap is already four.

Staging movement from adding F2 is a few to about 20 pairs/s and is comparable to the F1+F3 repeat spread (PQ F1+F3 itself ranges from 172 to 191 pairs/s). These figures are staging pairs/s, not display FPS.

## Shipping policy

Keep four workers and the 128-row / 512×512 caller-thread cutoff. Four is the last worker count that still beats the previous count by more than the repeat spread on full 4K frames, and it is what keeps PQ all-scopes and mixed F2 inside the 250 ms cadence. The cutoff saves under 2 ms when forced off, which does not affect that cadence.

## BT.2111 reference signal levels (F2 graticule)

Graticule marks cite **BT.2111-2**:

- **HLG (Table 2, 10-bit narrow-range):** nominal **75%** on highs = code **721** \[(721−64)/876 = 0.75\]; chroma-zero = code **64** → signal **0** in RGB48.
- **PQ (Table 4, 10-bit full-range):** nominal **~58%** on highs = code **593**; chroma-zero = code **0**.

Marks are **signal chroma**, not appearance-matched PQ/HLG panes.
