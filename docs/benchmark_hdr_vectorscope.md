# HDR BT.2020 vectorscope CPU benchmark

Accumulation, worker-sweep, and cutoff figures below are the earlier measurement of this same projection and were not repeated in this pass. Contention was remeasured on the worktree at `1b346c371e998fcb0ba1394879b0b75b417cb96d` with the interleaved, in-window harness in this change. No newer commit SHA is claimed.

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

`--benchmark` and `--contention` check bin equality before timing. Accumulation warmup is 2 and timed samples are 5; spread is max−min. Contention uses 3 repeats, a 3000 ms window, and a 250 ms scope cadence. Each repeat runs the baseline mask and then the F2-enabled mask before the next repeat. `scope_jobs` counts completions that finish inside the staging window; a job still running when that window ends is `scope_jobs_after_window` and is not a met cadence slot. `pairs_per_s` is concurrent FP16 `stage_region` throughput, not display FPS. `staging_p95_us` is the 95th percentile of those pair times.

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

Remeasured with `./tests/test_hdr_vectorscope --contention` after the harness change. Full-frame 3840×2160 RGB48, `stage_region` on a warmed scRGB buffer, scope ROI full frame, scope panes 512×256, interval 250 ms, window 3000 ms, repeats 3. Each repeat measures the baseline mask and then the F2-enabled mask. Shipping calls `compute_native_hdr_scope_job` (shared-peak pass included). `one_worker` uses the same optimized projection with `force_row_workers=1` plus the shared-peak pass. HLG skips the one-worker all-scopes mode. Neutral adds a no-scopes baseline next to F2. Ranges are the three repeats. Jobs are completions inside the staging window. `pairs_per_s` is staging throughput, not display FPS.

| Case | pairs/s | p95 µs | jobs | scope median µs | scope spread µs |
| --- | ---: | ---: | ---: | ---: | ---: |
| PQ no scopes | 184.5–201.2 | 5123–6713 | 0 | 0 | 0 |
| PQ F2 shipping | 181.2–198.4 | 5599–6118 | 12 | 47952–54492 | 4981–6887 |
| PQ F2 one worker | 182.7–195.8 | 5405–5696 | 12 | 165182–183857 | 29778–41935 |
| PQ F1+F3 shipping | 175.5–178.6 | 6194–7657 | 12 | 158854–170972 | 21018–79091 |
| PQ F1+F2+F3 shipping | 172.7–187.4 | 5855–6353 | 12 | 208195–230543 | 29952–44042 |
| PQ F1+F2+F3 one worker | 178.0–187.4 | 5778–6196 | 8–9 | 308031–346322 | 24490–51736 |
| HLG no scopes | 76.8–78.4 | 13885–13990 | 0 | 0 | 0 |
| HLG F2 shipping | 74.2–75.7 | 15062–15371 | 12 | 53735–55242 | 6667–22843 |
| HLG F2 one worker | 72.3–73.9 | 14147–14388 | 12 | 186106–190084 | 32850–47311 |
| HLG F1+F3 shipping | 67.8–69.5 | 15854–16705 | 11–12 | 232451–239798 | 36009–40289 |
| HLG F1+F2+F3 shipping | 67.5–69.2 | 15728–16370 | 10 | 282641–291385 | 28678–38988 |
| mixed no scopes | 209.5–215.5 | 4920–5198 | 0 | 0 | 0 |
| mixed F2 shipping | 194.1–201.3 | 5220–5559 | 12 | 217075–217761 | 16527–26973 |
| mixed F2 one worker | 197.5–205.9 | 5045–5672 | 3 | 759672–793812 | 47747–127979 |
| mixed F1+F3 shipping | 197.7–202.7 | 5165–5478 | 8–9 | 327619–341233 | 23226–39272 |
| mixed F1+F2+F3 shipping | 188.7–201.8 | 5199–5884 | 5 | 548681–566852 | 43958–66109 |
| mixed F1+F2+F3 one worker | 202.8–204.9 | 5102–5306 | 2 | 1089501–1149947 | 57005–114209 |
| neutral no scopes | 186.5–187.3 | 5631–5678 | 0 | 0 | 0 |
| neutral F2 shipping | 180.9–182.2 | 6068–6156 | 12 | 53823–54855 | 4247–6520 |
| neutral F2 one worker | 177.7–178.1 | 5857–5882 | 12 | 182700–190287 | 25566–45756 |

Paired deltas from the adjacent baseline, same repeat. A positive pairs/s delta means the F2-enabled mask staged faster.

| Pair | Δ pairs/s | Δ p95 µs | jobs |
| --- | ---: | ---: | ---: |
| PQ no scopes → F2 | −2.8, +11.2, −4.6 | +476, −958, +526 | 12 |
| PQ F1+F3 → F1+F2+F3 | +11.9, −5.9, −3.1 | −1802, +159, +96 | 12 → 12 |
| HLG no scopes → F2 | −3.7, −1.2, −2.6 | +1141, +1291, +1486 | 12 |
| HLG F1+F3 → F1+F2+F3 | −0.3, −0.6, −0.3 | −215, +52, −335 | 12/12/11 → 10 |
| mixed no scopes → F2 | −21.4, −13.1, −12.1 | +470, +361, +300 | 12 |
| mixed F1+F3 → F1+F2+F3 | −8.9, −0.8, −1.6 | +406, +34, +85 | 8/9/8 → 5 |
| neutral no scopes → F2 | −6.4, −4.3, −5.6 | +446, +390, +525 | 12 |

PQ and neutral F2 shipping stay inside the cadence (12 in-window jobs, about 48–55 ms). One worker also finishes those F2 jobs inside 250 ms, about 165–190 ms, with 12 jobs. Their paired staging deltas change by only a few pairs/s, and the PQ no-scopes comparison changes sign across repeats, so it is not a stable throughput tax. The repeatable cap evidence is elsewhere: PQ F1+F2+F3 shipping keeps 12 jobs at 208–231 ms, while one worker drops to 8–9 jobs at 308–346 ms. Mixed F2 shipping keeps 12 jobs at 217–218 ms; one worker falls to 3 in-window jobs at 760–794 ms.

HLG no-scopes is already about 77–78 pairs/s. Adding F2 costs about 1–4 pairs/s and 1.1–1.5 ms of p95, with 12 jobs at about 54–55 ms. HLG F1+F3 is about 232–240 ms, so F1+F2+F3 at 283–291 ms completes 10 jobs inside the window. Four F2 workers keep the F2 portion near 55 ms; the missed slots are that portion added to luminance work that is already near the cadence. The cap is already four.

Mixed SDR/HDR is the case whose conversion cost differs. No-scopes to F2 is a repeatable drop of about 12–21 pairs/s and 0.3–0.5 ms of p95, and four workers still meet 12 jobs. F1+F3 is already over the cadence (8–9 jobs, 328–341 ms). Adding F2 leaves 5 jobs at 549–567 ms. One worker on all three scopes leaves 2 jobs at about 1.09–1.15 s. These figures are staging pairs/s, not display FPS.

Some windows also finished one scope job after `staging_end`. Those are omitted from the job counts above.

## Shipping policy

Keep four workers and the 128-row / 512×512 caller-thread cutoff. The earlier worker sweep still shows each step from 1 to 4 workers beating the previous count by more than that row's spread on full 4K frames. The new paired contention runs agree: four workers are what keep PQ all-scopes and mixed F2 inside the 250 ms cadence, and one worker misses both. Mixed F1+F2+F3 stays over the cadence at four workers because F1+F3 alone is already about 330 ms; that does not justify a higher cap. The earlier cutoff comparison saves under 2 ms when four workers are forced below the gates, which does not move this cadence.

## BT.2111 reference signal levels (F2 graticule)

Graticule marks cite **BT.2111-2**:

- **HLG (Table 2, 10-bit narrow-range):** nominal **75%** on highs = code **721** \[(721−64)/876 = 0.75\]; chroma-zero = code **64** → signal **0** in RGB48.
- **PQ (Table 4, 10-bit full-range):** nominal **~58%** on highs = code **593**; chroma-zero = code **0**.

Marks are **signal chroma**, not appearance-matched PQ/HLG panes.
