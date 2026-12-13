# HDR BT.2020 vectorscope CPU benchmark

## Command

```bash
make tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention
```

## Vectorization evidence (g++ 13.3.0, `-Ofast`, x86_64)

```bash
g++ -Ofast -std=c++14 -Isrc -Ithird_party $SDL3_CFLAGS -fopt-info-vec-optimized -c -o /tmp/hdr_vectorscope_vec.o src/hdr_vectorscope.cpp 2>&1 | rg 'project_batch_cb_cr_floats|loop vectorized'
```

The BT.2020 float projection inner loop in `project_batch_cb_cr_floats` (`src/hdr_vectorscope.cpp`, ~line 202) reports `loop vectorized using 16 byte vectors`. Bin assignment uses per-pixel `project_rgb48_to_bin_indices` (double, scalar). `increment_bins_from_indices` stays scalar.

## Observed results (Linux x86_64, g++ 13.3.0, `-Ofast -g3`, hc=24)

Representative `./tests/test_hdr_vectorscope --benchmark` output:

```
3840x2160 PQ serial_median_us≈98229 parallel_median_us≈28705 speedup_x≈3.42
3840x2160 neutral_collision serial_median_us≈103601 parallel_median_us≈28778 speedup_x≈3.60
cutoff below_row_cutoff roi=3840x127 slots=0 serial_fallback=1
cutoff at_pixel_cutoff roi=2048x128 slots=4 serial_fallback=0
```

`./tests/test_hdr_vectorscope --contention` reports matched-cadence staging `pairs_per_s`, `staging_p95_us`, and completed scope jobs for `no_scopes`, `F1+F3`, `F2`, `F1+F2+F3`, including a `mixed_sdr_hdr` fixture (PQ left, BT.709 SDR right).

## BT.2111 reference signal levels (F2 graticule)

Graticule marks cite **BT.2111-2**:

- **HLG (Table 2, 10-bit narrow-range):** nominal **75%** on highs = code **721** \[(721−64)/876 = 0.75\]; chroma-zero = code **64** → signal **0** in RGB48.
- **PQ (Table 4, 10-bit full-range):** nominal **~58%** on highs = code **593**; chroma-zero = code **0**.

Marks are **signal chroma**, not appearance-matched PQ/HLG panes.