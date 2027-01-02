# HDR BT.2020 vectorscope (F2) CPU benchmark

## Commands

From the repository root with SDL3/SDL3_ttf configured (set `SDL3_PREFIX` if needed):

```bash
make OPTFLAGS=-Ofast tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention
```

Only if a two-worker result is needed to choose a policy:

```bash
HDR_VECTORSCOPE_BENCH_TWO_WORKERS=1 ./tests/test_hdr_vectorscope --contention
```

This adds forced two-worker F2 windows where the shipping policy uses more than two workers.

## Fixtures and equality checks

Both panes are 3840×2160 full-range RGB48 with a full-frame `Stretch` ROI. The mixed pairs combine BT.2020 PQ (left) with either BT.709 SDR or BT.2020 HLG (right). The five-band synthetic scene uses seeds 1 and 2 for the two panes; PQ includes 10,000-nit peak stripes, HLG uses the BT.2100 scene OETF, and SDR uses inverse gamma 2.4 and a 100-nit reference white. The neutral collision fixture uses two PQ frames, gray codes 30,000 and 48,000. Each pane has 8,294,400 hits in the neutral bin at flat index 33,024.

Before any timings for a fixture, an independent pixel traversal and exact rational BT.2100 bin projection verify every bin and the valid count in each pane for each F2 policy. The SDR reference converts linear BT.2020 to PQ RGB48 for every pixel, bypassing the lookup table.

## Mixed PQ and SDR update

The SDR pane now uses a shared 352 KiB table to estimate PQ values in grid units. If either axis is within 1/32 of a bin boundary, the scan uses the full PQ RGB48 conversion for that pixel. This applies to both Cb/Cr and B′/R′ axes. Native PQ and HLG still use their input signals directly.

On the Linux host below, five paired runs alternated the order of the baseline (`cecebfd`) and updated binaries. The table shows the median of each binary's five reported medians. All bin and sample counts matched the reference in every run.

| Paired 4K fixture | One worker before | One worker after | Four workers before | Four workers after |
|---|---:|---:|---:|---:|
| PQ / BT.709 SDR | 345.92 ms | 119.86 ms | 90.67 ms | 33.95 ms |
| PQ / HLG | 38.47 ms | 38.44 ms | 12.12 ms | 12.05 ms |
| PQ / PQ neutral | 48.54 ms | 47.71 ms | 12.85 ms | 12.63 ms |

With all three scopes enabled, the PQ/SDR CPU staging test completed **7 of 8** scheduled updates in each two-second window, up from **5 of 8**. Staging throughput held at 233 and 235 pairs/s in the two runs. These figures measure CPU work only. The original measurements below predate the lookup table.

## Host and compiler

Measured the review repairs applied to `667bf4a8e49c` on x86-64 Linux, Intel Core i7-13700K (24 logical CPUs), GCC 13.3.0, `-Ofast -std=c++14`, SDL 3.4.20 and SDL_ttf 3.2.2. The display staging proxy used 24 workers; the production F2 scan used four.

```bash
g++ -Ofast -std=c++14 -S src/hdr_vectorscope_projection.cpp -o /dev/null -fopt-info-vec-optimized
```

GCC reports `src/hdr_vectorscope_projection.cpp:44:23: optimized: loop vectorized using 16 byte vectors`. This is the second inner loop in `rgb48_native_indices_batch`, called for each production row batch: the built object contains packed `mulpd`, `subpd`, `addpd` and `cvttpd2dq` in that loop. RGB48 unpacking precedes it and the density-bin scatter follows separately. Binary64 arithmetic is bounded away from the rounding thresholds for every RGB48 input; an independent integer reference verifies the bin results.

## Standalone F2

`--benchmark` compares the production row scan forced to one worker with the unmodified shipping policy. Each sample covers accumulation on both panes, including dispatch and reduction. Each policy gets one untimed warmup pair and six timed pairs, reversing which policy goes first on alternating repeats. Spread is max minus min. The actual shipping worker count is reported from the dispatch slots checked during verification.

| Paired 4K fixture | One worker median / spread (ms) | Four workers median / spread (ms) | Speedup |
|---|---:|---:|---:|
| PQ / BT.709 SDR | 375.49 / 5.60 | 97.09 / 1.06 | 3.87× |
| PQ / HLG | 41.73 / 1.17 | 13.38 / 0.45 | 3.12× |
| PQ / PQ neutral | 49.57 / 0.54 | 13.68 / 0.31 | 3.62× |

## Playback contention (CPU staging proxy)

`--contention` repeatedly stages both panes through `hdr_native_fp16_upload::stage_region` with the default display-sized `RowWorkers` pool and one staging buffer. It does not measure decode, SDL upload, or presentation.

The six conditions per fixture are no scopes; F2-only with one worker or shipping workers; F1+F3 only; and F1+F2+F3 with one F2 worker or shipping F2 workers. F1 and F3 always use the same production optimized routines and each pane's own transfer metadata. Only F2's worker policy changes between the two F2-only or two all-scope windows.

Every window warms one staging pair and, when enabled, one scope job on its own submitting thread. Both loops then share a two-second window with eight 250 ms scope opportunities. A busy scope worker takes the newest due tick when ready; it does not replay a backlog. Only staging pairs and full scope jobs completed by the shared deadline count. Throughput divides completed staging pairs by the fixed two seconds; p95 is the nearest-rank staging-pair latency. The completed jobs per interval is the number of completed full scope jobs divided by eight. F2 time reports accumulation on both panes, for completed jobs only.

Each condition runs twice, first in forward order and then in reverse. The default matrix takes 72 seconds of timed windows (96 with the distinct two-worker arms), plus fixture generation, checks, warmups, and in-flight work at the deadline.

### Observed results

The run included the extra two-worker comparisons. Each table entry shows repeats 1 and 2, separated by `;`. F2 times are median (spread) in ms.

| Pair | Scopes | F2 workers | Staging pairs/s | Staging p95 (ms) | Jobs out of 8 | F2 time (ms) |
|---|---|---:|---|---|---|---|
| PQ / SDR | None | 0 | 235; 227.5 | 4.473; 4.577 | — | — |
| | F2 | 1 | 227; 222 | 4.582; 4.714 | 3; 3 | 590.42 (96.04); 623.43 (75.90) |
| | F2 | 2 | 228; 227 | 4.587; 4.585 | 6; 6 | 336.38 (53.92); 314.62 (44.97) |
| | F2 | 4 | 223.5; 215 | 4.730; 4.926 | 8; 8 | 185.29 (51.28); 193.32 (49.13) |
| | F1+F3 | 0 | 223.5; 220 | 4.689; 4.899 | 6; 6 | — |
| | All | 1 | 226.5; 225.5 | 4.601; 4.628 | 2; 2 | 644.35 (54.98); 577.77 (41.27) |
| | All | 2 | 225; 226 | 4.613; 4.607 | 3; 3 | 341.59 (11.51); 291.66 (53.10) |
| | All | 4 | 225; 222 | 4.670; 4.783 | 4; 4 | 163.64 (18.45); 180.51 (26.47) |
| PQ / HLG | None | 0 | 113; 109 | 9.750; 9.727 | — | — |
| | F2 | 1 | 107; 107.5 | 9.950; 9.881 | 8; 8 | 68.45 (10.73); 68.36 (9.27) |
| | F2 | 2 | 108; 107.5 | 9.934; 10.037 | 8; 8 | 37.24 (6.76); 37.01 (7.20) |
| | F2 | 4 | 107.5; 108.5 | 10.173; 10.141 | 8; 8 | 24.92 (6.12); 22.35 (4.42) |
| | F1+F3 | 0 | 101; 101 | 11.030; 11.093 | 8; 8 | — |
| | All | 1 | 100; 100 | 11.051; 11.028 | 7; 7 | 66.67 (7.79); 68.69 (8.39) |
| | All | 2 | 100; 100 | 11.109; 11.019 | 7; 7 | 36.06 (4.21); 37.19 (5.85) |
| | All | 4 | 100.5; 100.5 | 11.036; 11.010 | 8; 8 | 25.14 (9.61); 23.51 (9.28) |
| Neutral | None | 0 | 193.5; 187.5 | 5.399; 5.608 | — | — |
| | F2 | 1 | 191.5; 189 | 5.445; 5.565 | 8; 8 | 71.00 (6.88); 72.67 (10.44) |
| | F2 | 2 | 190.5; 191 | 5.650; 5.627 | 8; 8 | 38.55 (6.55); 37.23 (2.89) |
| | F2 | 4 | 191.5; 190.5 | 5.721; 5.747 | 8; 8 | 22.45 (5.35); 22.45 (3.74) |
| | F1+F3 | 0 | 186; 185.5 | 5.960; 6.023 | 8; 8 | — |
| | All | 1 | 185; 185 | 5.983; 5.938 | 8; 8 | 70.87 (4.21); 71.71 (5.92) |
| | All | 2 | 183.5; 184.5 | 5.940; 5.959 | 8; 8 | 38.19 (1.80); 37.71 (3.65) |
| | All | 4 | 183.5; 183 | 5.991; 5.999 | 8; 8 | 22.68 (3.48); 22.80 (3.19) |

| Pair | F2 minus none: pairs/s | F2 minus none: p95 (ms) | All minus F1+F3: pairs/s | All minus F1+F3: p95 (ms) |
|---|---|---|---|---|
| PQ / SDR | −11.5; −12.5 | +0.257; +0.349 | +1.5; +2.0 | −0.019; −0.116 |
| PQ / HLG | −5.5; −0.5 | +0.423; +0.414 | −0.5; −0.5 | +0.006; −0.083 |
| Neutral | −2.0; +3.0 | +0.322; +0.139 | −2.5; −2.5 | +0.031; −0.024 |

The deltas use the four-worker conditions. In the slow PQ/SDR case F2 alone costs about 5% of staging throughput, but four workers complete 8/8 scope jobs versus 6/8 with two workers and 3/8 with one. With all scopes, the same mix is limited by scope work: F1+F3 alone completes 6/8 jobs and adding F2 with four workers reduces that to 4/8, versus 3/8 with two. The near-flat staging delta in that comparison does not imply equivalent work or cadence. For PQ/HLG, only the four-worker all-scopes condition sustains 8/8, with a 0.5 pair/s staging reduction relative to F1+F3. Four workers preserve the neutral case's scope cadence. Keep the existing `min(4, hardware_threads/2)` cap and small-ROI serial fallback: reducing the cap traded away scope refreshes on this host without recovering a staging budget. These figures do not qualify actual native HDR playback on Windows or macOS.