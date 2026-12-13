# HDR BT.2020 vectorscope CPU benchmark

## Command

```bash
make tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention
```

## Vectorization evidence (g++ 13.3.0, `-Ofast`, x86_64)

```bash
g++ -Ofast -std=c++14 -Isrc -Ithird_party $SDL3_CFLAGS -fopt-info-vec-optimized -c -o /tmp/hdr_vectorscope_vec.o src/hdr_vectorscope.cpp 2>&1 | rg 'project_batch|loop vectorized'
```

The BT.2020 float projection inner loop in `project_batch_cb_cr_floats` (`src/hdr_vectorscope.cpp`, ~line 202) reports `loop vectorized using 16 byte vectors` (with an 8-byte epilogue). The uint16 gather loop above it stays scalar. Shipping bin assignment uses per-pixel `project_rgb48_signal` for deterministic rounding; `increment_bins_from_indices` and `round_batch_cb_cr_to_indices` stay scalar.

## Observed results (Linux x86_64, g++ 13.3.0, `-Ofast -g3`, hc=24)

Representative `./tests/test_hdr_vectorscope --benchmark` output:

```
3840x2160 PQ serial_median_us=98229 parallel_median_us=28705 speedup_x=3.42
3840x2160 HLG serial_median_us=95873 parallel_median_us=28234 speedup_x=3.40
3840x2160 chroma serial_median_us=97873 parallel_median_us=28226 speedup_x=3.47
3840x2160 neutral_collision serial_median_us=103601 parallel_median_us=28778 speedup_x=3.60
cutoff below_row_cutoff roi=3840x127 slots=0 serial_fallback=1
cutoff below_pixel_cutoff roi=2047x128 slots=0 serial_fallback=1
cutoff at_pixel_cutoff roi=2048x128 slots=4 serial_fallback=0
```

Run `./tests/test_hdr_vectorscope --contention` on delivery hardware for paired staging throughput with F2-only and F1+F2+F3 scope combinations.

## BT.2111 reference signal levels (F2 graticule)

Graticule marks cite **BT.2111-2** Table 2 (PQ nominal **58%** peak, 10-bit code **602**) and Table 3 (HLG nominal **75%**, code **768**) for gray. Chromatic bars use the published high codes scaled to RGB48; chroma-zero components are **signal zero** (RGB48 **0**), because table code **64** is narrow-range black only. Marks are **signal chroma**, not appearance-matched PQ/HLG panes — coincident traces do not imply perceptual match.