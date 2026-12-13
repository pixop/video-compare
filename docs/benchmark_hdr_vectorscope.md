# HDR BT.2020 vectorscope CPU benchmark

## Command

```bash
make tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention
```

## Vectorization evidence (g++ 13.3.0, `-Ofast`, x86_64)

```bash
g++ -Ofast -std=c++14 -Isrc -Ithird_party $SDL3_CFLAGS -fopt-info-vec-optimized -c -o /tmp/hdr_vectorscope_vec.o src/hdr_vectorscope.cpp
```

`project_bt2020_cb_cr_batch` (the double BT.2100 loop whose Cb/Cr values are rounded into density bins) reports `loop vectorized using 16 byte vectors`. The shipping object contains `mulpd` in `accumulate_row_range_optimized`. `increment_bins_from_indices` is not in the vectorization report and stays a scalar increment. A vectorized clear or reduction is not this evidence.

## Observed results (Linux x86_64, g++ 13.3.0, `-Ofast -g3`, hc=24)

Representative `./tests/test_hdr_vectorscope --benchmark` on this host (g++ 13.3.0, `-Ofast -g3`, hc=24, shipping cap 4). Paired accumulation includes clears, dispatch, and reduction. Outputs were checked equal before timing. Warmup 2, timed 5, spread = max−min.

```
3840x2160 PQ serial_median_us=91656 serial_spread_us=1412 parallel_median_us=24700 parallel_spread_us=574 speedup_x=3.71
3840x2160 HLG serial_median_us=91333 serial_spread_us=3533 parallel_median_us=25197 parallel_spread_us=298 speedup_x=3.62
3840x2160 chroma serial_median_us=88497 serial_spread_us=1321 parallel_median_us=25127 parallel_spread_us=360 speedup_x=3.52
3840x2160 neutral_collision serial_median_us=96898 serial_spread_us=1123 parallel_median_us=25437 parallel_spread_us=439 speedup_x=3.81
cutoff below_row_cutoff roi=3840x127 slots=0 serial_fallback=1
cutoff below_pixel_cutoff roi=2047x128 slots=0 serial_fallback=1
cutoff at_pixel_cutoff roi=2048x128 slots=4 serial_fallback=0
```

Four workers are the shipping cap (`min(4, hardware_concurrency/2)`). The ~3.5–3.8× paired speedup on 3840×2160, including the neutral high-collision case, is why the cap stays at four rather than the caller thread. Regions under 128 rows or under 512×512 pixels stay on the caller thread (`slots=0`).

`./tests/test_hdr_vectorscope --contention` (same host and flags, 3 s window, 250 ms cadence, full-frame 3840×2160 FP16 staging). `no_scopes` records `scope_jobs=0`. Repeat 1, parallel vectorscope:

```
PQ no_scopes pairs_per_s=196.9 staging_p95_us=5454 scope_jobs=0
PQ F2 pairs_per_s=177.7 staging_p95_us=6267 scope_jobs=13 vectorscope_median_us=54840
PQ F1+F3 pairs_per_s=187.2 staging_p95_us=5960 scope_jobs=12 vectorscope_median_us=152939
PQ F1+F2+F3 pairs_per_s=170.4 staging_p95_us=6580 scope_jobs=12 vectorscope_median_us=224713
mixed_sdr_hdr F2 pairs_per_s=196.4 staging_p95_us=5515 scope_jobs=12 vectorscope_median_us=223633
neutral_collision F2 pairs_per_s=174.1 staging_p95_us=6418 scope_jobs=12 vectorscope_median_us=55738
```

Parallel F2 on PQ drops staging from about 197 to 178 pairs/s and keeps the 250 ms cadence (12–13 jobs). Serial F2 on the same fixture is about 171–173 ms median, so four workers are what keeps F2 inside the cadence. The caller-thread cutoff stays at 128 rows and 512×512 pixels, where dispatch slots fall to zero. These figures are staging pairs/s, not display FPS.

## BT.2111 reference signal levels (F2 graticule)

Graticule marks cite **BT.2111-2**:

- **HLG (Table 2, 10-bit narrow-range):** nominal **75%** on highs = code **721** \[(721−64)/876 = 0.75\]; chroma-zero = code **64** → signal **0** in RGB48.
- **PQ (Table 4, 10-bit full-range):** nominal **~58%** on highs = code **593**; chroma-zero = code **0**.

Marks are **signal chroma**, not appearance-matched PQ/HLG panes.