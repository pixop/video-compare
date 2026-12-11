# HDR luminance histogram CPU benchmark

Record measurements on the **exact candidate git SHA** after a full build. Link this file from the PR body.

## Command (after `make` / `make check`)

```bash
SHA=$(git rev-parse HEAD)
./tests/test_hdr_luminance_histogram --benchmark
```

`tests/test_hdr_luminance_histogram --benchmark` times both panes at 1920×1080 and 3840×2160 for PQ, HLG, and BT.709 SDR on a deterministic RGB48 pattern, with warmup and median of five runs, comparing `accumulate_pane_histogram_scalar_baseline` (per-pixel primaries-aware conversion) vs `accumulate_pane_histogram_optimized` (row visitor with batched HLG gathers). Bin equality is checked before printing timings.

## Report fields

- git SHA, CPU model, compiler and `OPTFLAGS`
- Deterministic fill pattern and ROI (full frame unless noted)
- Warmup iterations, timed iterations, median and spread (µs) for **both** panes at 1080p and 4K per transfer
- Note whether conversion batches vectorize under the reported compiler flags (inspect assembly or compiler remarks); bin scatter stays scalar

## Measured locally (uncommitted worktree)

Not a clean commit. `git rev-parse HEAD` was `6fb4e5fba5fbad1df8381ad4d3d89306f20557a7`. The binary included uncommitted edits to `src/hdr_luminance_histogram.cpp` and `tests/test_hdr_luminance_histogram.cpp` (binary search on the precomputed edge table; benchmark spread print).

- CPU: Intel Core i7-13700K (24 threads)
- Compiler: g++ 13.3.0, `OPTFLAGS=-Ofast`, `SDL3_PREFIX=/tmp/video-compare-sdl3-prefix`
- Fill: full-frame RGB48, both panes, `nits = 5 + (x*7 + y*11 + seed) % 950` then `pq_sample` (PQ code). The same codes are decoded as PQ, HLG, or BT.709 according to the frame transfer. This times those decoders; it is not a transfer-accurate HLG or SDR encode.
- Warmup 2, timed 5, spread = max−min of the five samples. Bin arrays matched before each line was printed.

| Size | Transfer | Scalar median µs | Scalar spread µs | Optimized median µs | Optimized spread µs |
|------|----------|------------------|------------------|---------------------|---------------------|
| 1920×1080 | PQ | 59552 | 330 | 36106 | 787 |
| 1920×1080 | HLG | 92752 | 375 | 53410 | 320 |
| 1920×1080 | SDR | 55113 | 383 | 55640 | 654 |
| 3840×2160 | PQ | 238022 | 1169 | 143230 | 3070 |
| 3840×2160 | HLG | 371342 | 1569 | 213239 | 901 |
| 3840×2160 | SDR | 219990 | 1664 | 222087 | 1286 |

PQ and HLG optimized scans are about 1.65× and 1.74× the scalar median. SDR stays on per-pixel photometry in both paths and is within the sample spread (optimized slightly slower). The shared optimized scan stays, because the PQ/HLG gain is measured and the bins match.

GCC `-fopt-info-vec-optimized` on `hdr_luminance_histogram.cpp` (`-Ofast`): `hlg_scene_luminance_batch`’s BT.2020 dot-product loop (`hdr_luminance_scope_row.h` line 53) vectorized with 16-byte and 8-byte vectors. The LUT gather loop above it was not reported as vectorized. PQ and SDR pixel loops and the histogram bin increments were not reported as vectorized. Bin scatter stays scalar.

Linux CI agents may lack SDL3 dev packages for a full app build; hosted `build-linux` / `integration-linux` jobs are the authoritative compile gate for merge. This session did not run those hosted jobs.