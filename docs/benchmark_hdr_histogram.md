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

Linux CI agents may lack SDL3 dev packages for a full app build; hosted `build-linux` / `integration-linux` jobs are the authoritative compile gate for merge.