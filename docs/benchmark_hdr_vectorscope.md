# HDR BT.2020 vectorscope CPU benchmark

Methodology matches `docs/benchmark_hdr_histogram.md` where noted. Run locally:

```bash
make SDL3_PREFIX=/tmp/video-compare-sdl3-prefix tests/test_hdr_vectorscope
tests/test_hdr_vectorscope --benchmark
```

## Host and flags (reference run)

- Linux x86_64, 24 hardware threads reported
- Shipping test build: `g++ 13.3.0`, `-Ofast -std=c++14` (see `tests/tests.mk`)
- Full-frame ROI on **3840×2160** RGB48 BT.2020 PQ and HLG panes; varied chroma fills (deterministic seeds 1/2)
- Warmups: 2; timed repeats: 5 (median/spread reported by the test harness)
- Baseline: `accumulate_pane_vectorscope_serial_row_scan` (both panes)
- Candidate: `accumulate_pane_vectorscope_optimized` (RowWorkers, ≤4 workers, ≤½ HC)

### Example timings (median μs, both panes, clearing + dispatch + reduction)

| Scene | Serial | Optimized | Neutral 4K collision (optimized, one pane) |
|-------|--------|-----------|-----------------------------------------------|
| PQ varied chroma | ~59k | ~16k | ~9–11k |
| HLG varied chroma | ~59k | ~16k | ~9–11k |

Playback staging contention (no scopes vs F2 vs F1+F2+F3 under concurrent FP16 `stage_region`) follows the histogram harness in `tests/test_hdr_luminance_histogram --contention`; run the same window with vectorscope windows open in the app or extend the vectorscope test binary analogously before release.

## Compiler vectorization (`hdr_vectorscope.cpp`)

Optimized probe (not the debug `make` default):

```bash
g++ -std=c++14 -Ofast -march=x86-64 -mtune=generic \
  -Isrc -Ithird_party -I/usr/local/include/ -I/tmp/video-compare-sdl3-prefix/include \
  -c src/hdr_vectorscope.cpp -fopt-info-vec-optimized -fopt-info-vec-missed
```

GCC **13.3.0** on x86_64 generic:

| Loop | Location | Result |
|------|----------|--------|
| RGB48 deinterleave to SoA (`rs`/`gs`/`bs`) | `project_rgb48_span_to_bin_indices_internal` | **Vectorized** (4-byte vectors) |
| Table 6 bin index (`project_rgb48_batch_table6`) | fixed-point `int64` chroma | **Not vectorized** (`int64` division / unsupported widened ops) |
| Density scatter (`scatter_bins`) | indexed `++bins[]` | **Not vectorized** (irregular gathers; collision-safe by design) |
| Worker reduction (`merge_pane_vectorscope`) | `uint64_t` add | **Vectorized** (16-byte vectors) |

Portable path: SoA gather + scalar Table 6 projection + scalar scatter; parallelism comes from RowWorkers on 4K rows, not SIMD on scatter.