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

Latest run on this host (`compiler=13.3.0`, `hc=24`, warmups=2, repeats=5):

| Fill | serial_median_us | serial_spread_us | optimized_median_us | optimized_spread_us | neutral_serial_median_us | neutral_optimized_median_us |
|------|------------------|------------------|---------------------|---------------------|--------------------------|-----------------------------|
| PQ 3840×2160 | 48881 | 1658 | 12920 | 283 | 61355 | 16607 |
| HLG 3840×2160 | 47033 | 372 | 12785 | 331 | 61274 | 16432 |

### Playback contention (`--contention`)

3s window × **3 repeats** (median/spread across repeats), 250ms scope cadence, concurrent FP16 `stage_region` on both 4K panes. Modes: `staging_only`, `F1+F3` (luminance-only baseline with both scopes open), `F2`, `F1+F2+F3`. F1/F3 always use the optimized RowWorkers path; `serial` vs `parallel` toggles vectorscope accumulation only. Chroma fixture uses independent per-channel narrow-range sweeps (≥64 nonempty bins on 4K). `scope_jobs_median` counts completed scope ticks only when a mode runs waveform/histogram/vectorscope work (staging-only stays 0). Staging measures CPU FP16 upload contention only, not panel HDR output.

| Mode | vectorscope | pairs_per_s_median | pairs_per_s_spread | staging_p95_median_us | staging_p95_spread_us | scope_jobs_median | scope_jobs_spread | scope_median_us | scope_median_spread_us |
|------|-------------|--------------------|--------------------|-----------------------|-----------------------|-------------------|-------------------|-----------------|--------------------------|
| staging_only | n/a | 188.05 | 3.41 | 5726 | 264 | 0 | 0 | 0 | 0 |
| F1+F3 | n/a | 179.09 | 18.59 | 6254 | 2300 | 12 | 1 | 168758 | 7273 |
| F2 | serial | 171.03 | 18.07 | 6266 | 1912 | 12 | 0 | 90786 | 10466 |
| F2 | parallel | 172.41 | 0.88 | 6612 | 14 | 12 | 1 | 29935 | 2167 |
| F1+F2+F3 | serial | 160.63 | 1.13 | 6971 | 93 | 11 | 0 | 281898 | 7631 |
| F1+F2+F3 | parallel | 159.00 | 0.97 | 7059 | 26 | 12 | 0 | 219727 | 5831 |

Compared with `staging_only`, parallel F2 under staging load completes scope ticks in ~30 ms median per repeat versus ~91 ms serial (median-of-repeat medians; spreads are across the three 3s windows). With F1+F3 already open, adding parallel F2 holds ~159 pairs/s versus ~179 pairs/s luminance-only (~220 ms versus ~169 ms scope medians per repeat).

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
| RGB48 deinterleave → SoA (`project_rgb48_span_to_bin_indices_internal`, line ~184) | **Vectorized** (4-byte vectors) |
| Table 6 grid quotients (`project_rgb48_batch_table6`, first inner loop: double Ym/Cb/Cr numerators → `cb_q`/`cr_q`) | **Vectorized** (16-byte vectors; `mulpd`/`addpd` in object code) |
| Table 6 nearest-bin pack (`project_rgb48_batch_table6`, second inner loop: `llround` + clamp → `out_bins`) | Scalar (irregular rounding; keeps half-away-from-zero parity with int64 scalar `table6_grid_from_rgb48`) |
| `scatter_bins` indexed increments | Scalar (irregular gathers; collision-safe) |

`tests/test_hdr_vectorscope` verifies `project_rgb48_batch_table6` against an independent `__int128` rational oracle (`test_batch_table6_matches_oracle`).