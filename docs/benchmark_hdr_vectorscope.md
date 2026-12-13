# HDR BT.2020 vectorscope CPU benchmark

Run locally:

```bash
make SDL3_PREFIX=/tmp/video-compare-sdl3-prefix tests/test_hdr_vectorscope
tests/test_hdr_vectorscope --benchmark
tests/test_hdr_vectorscope --contention   # ~27s, FP16 stage_region + scope cadence
```

## Host and flags (reference)

- Linux x86_64, 24 hardware threads reported
- Test binary: `g++ 13.3.0`, `-Ofast -std=c++14`
- ROI: full **3840×2160** BT.2020 RGB48 per pane
- Warmups: 2; timed repeats: 5 (median/spread)
- Serial: `accumulate_pane_vectorscope_serial_row_scan` (both panes)
- Optimized: `accumulate_pane_vectorscope_optimized` (RowWorkers, ≤4 workers, ≤½ HC)

### Paired varied-chroma and neutral collision (median μs, both panes)

Latest run on this host (`compiler=13.3.0`, `hc=24`):

| Fill | serial_median_us | optimized_median_us | neutral_serial_median_us | neutral_optimized_median_us |
|------|------------------|---------------------|--------------------------|-----------------------------|
| PQ 3840×2160 | 66071 | 18061 | 74804 | 19233 |
| HLG 3840×2160 | 66720 | 17756 | 73897 | 19115 |

### Playback contention (`--contention`)

3s window × **3 repeats** (median/spread across repeats), 250ms scope cadence, concurrent FP16 `stage_region` on both 4K panes. Modes: `staging_only`, `F1+F3` (luminance only baseline), `F2`, `F1+F2+F3`. F1/F3 always use the optimized RowWorkers path; `serial` vs `parallel` toggles vectorscope accumulation only. Chroma fixture uses independent per-channel narrow-range sweeps (≥64 nonempty bins on 4K). Staging measures CPU FP16 upload contention only, not panel HDR output.

| Mode | vectorscope | pairs_per_s | staging_p95_us | scope_jobs | scope_median_us |
|------|-------------|-------------|----------------|------------|-----------------|
| staging_only | serial | 190.6 | 5614 | 12 | 0 |
| F2 | serial | 188.7 | 5699 | 12 | 91465 |
| F1+F2+F3 | serial | 173.8 | 7595 | 7 | 410952 |
| staging_only | parallel | 183.0 | 7265 | 12 | 0 |
| F2 | parallel | 189.8 | 5873 | 12 | 33722 |
| F1+F2+F3 | parallel | 169.9 | 7702 | 12 | 212679 |

Incremental F2 (parallel vs staging_only): ~190 pairs/s versus ~183–190 pairs/s; scope job median ~34 ms with parallel RowWorkers versus ~91 ms serial under the same staging load. F1+F2+F3 serial path completes fewer scope jobs in the window because luminance scopes dominate CPU.

## Compiler vectorization (`hdr_vectorscope.cpp`)

Probe build (same flags as above):

```bash
g++ -std=c++14 -Ofast -march=x86-64 -mtune=generic \
  -Isrc -Ithird_party -I/usr/local/include/ -I/tmp/video-compare-sdl3-prefix/include \
  -c src/hdr_vectorscope.cpp -fopt-info-vec-optimized -fopt-info-vec-missed
```

GCC **13.3.0** x86_64 generic:

| Loop | Result |
|------|--------|
| RGB48 deinterleave → SoA (`project_rgb48_span_to_bin_indices_internal`) | **Vectorized** (4-byte vectors) |
| Table 6 chroma math (`project_rgb48_batch_table6` first loop: float Y′/Cb/Cr) | **Vectorized** (8- and 16-byte vectors) |
| Table 6 nearest-bin index (`table6_grid_from_rgb48`, double `lround` on uint16 inputs) | Scalar (exact boundary rounding; float SIMD chroma loop precedes it) |
| `scatter_bins` indexed increments | Scalar (irregular gathers; collision-safe) |

`tests/test_hdr_vectorscope` verifies `project_rgb48_batch_table6` against an independent float oracle (`test_batch_table6_matches_oracle`).