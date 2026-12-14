# HDR BT.2020 vectorscope (F2) CPU benchmark

Measured from this worktree after the benchmark harness landed. Bin arrays were compared between `accumulate_pane_vectorscope_scalar_baseline` and `accumulate_pane_vectorscope_optimized` before each timing line was printed.

## Commands

```bash
make tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention
```

`--benchmark` times both panes (dispatch + reduction included). Warmup 2, timed 5, spread = max−min. `--contention` is separate.

## Host

- CPU: Intel Core i7-13700K (24 threads)
- Compiler: g++ 13.3.0, `OPTFLAGS=-Ofast`, `SDL3_PREFIX` = pstack-deps SDL3 3.4.20
- Shipping pool: `min(4, hardware_threads/2)` = 4 on this host
- Scene: five horizontal bands (same fixture as `test_hdr_vectorscope`), seeds 1/2 per pane, full-frame ROI
- PQ: SMPTE ST 2084 scene encoding with 10,000-nit peak stripes
- HLG: BT.2100 inverse OETF of the same relative scene light
- BT.709 SDR: inverse gamma 2.4 with default 100-nit white (derived PQ path in scope)

## Serial vs parallel (both panes)

| Size | Transfer | Serial median µs | Serial spread µs | Parallel median µs | Parallel spread µs | Speedup |
|------|----------|------------------|------------------|--------------------|--------------------|---------|
| 1920×1080 | PQ | 20476 | 581 | 5890 | 1457 | 3.48× |
| 1920×1080 | HLG | 20462 | 515 | 5647 | 673 | 3.62× |
| 1920×1080 | SDR | 192749 | 1892 | 49796 | 1287 | 3.87× |
| 3840×2160 | PQ | 79518 | 932 | 19038 | 105 | 4.18× |
| 3840×2160 | HLG | 78772 | 1058 | 19335 | 311 | 4.07× |
| 3840×2160 | SDR | 770149 | 4166 | 196843 | 16176 | 3.91× |

High-collision neutral case on 3840×2160 PQ (flat gray, all samples in one bin): serial 39,802 µs; parallel 10,370 µs; 33,024 samples in the collision bin. Bins matched serial before timing.

Production policy at 512×512 still dispatches four row workers on this host (`512×512` meets the pixel cutoff; `512` rows meet the row cutoff).

## GCC vectorization (RGB→bin projection)

```bash
g++ -g3 -Ofast -std=c++14 -Isrc -Ithird_party -I$SDL3_PREFIX/include \
  -c src/hdr_vectorscope.cpp -fopt-info-vec-optimized -fopt-info-vec-missed=/tmp/vec.txt
rg 'hdr_vectorscope.cpp' /tmp/vec.txt
```

On this host, g++ 13.3.0 reports:

- **Optimized:** `merge_pane_vectorscope` worker reduction (`hdr_vectorscope.cpp:312`) vectorizes with 16-byte vectors.
- **Missed:** `project_rgb48_native_indices_batch` (`hdr_vectorscope.cpp:224–228`) — `couldn't vectorize loop` / `unsupported data-type float` on the interleaved RGB48→float loads in the isolated projection batch.

An ffp-contract-safe SoA unpack+project path vectorizes the contiguous projection loop, but under `OPTFLAGS=-Ofast` it fails the 512×512 bit-identical check against the scalar reference even with `#pragma GCC novector` on the projection loop (investigation ongoing). The shipping path keeps the scalar interleaved batch projection separated from scatter increments and relies on row parallelism for the measured ~4× 4K speedup.

## Playback contention (CPU staging proxy)

Two 3840×2160 panes staged through `hdr_native_fp16_upload::stage_region` on a 24-thread `RowWorkers` pool (display default). Scope thread uses the vectorscope/histogram/waveform pool separately. Scope interval 250 ms, window 3000 ms, two repeats alternating serial then parallel vectorscope accumulation. Counted wall time ≈3,000,000 µs per window.

| Transfer | Mode | Repeat | Vectorscope | Staging pairs/s | Staging p95 µs | Scope jobs | Vectorscope median µs | Vectorscope spread µs |
|----------|------|--------|-------------|-----------------|----------------|------------|----------------------|------------------------|
| PQ | F2 | 0 | serial | 194.9 | 5535 | 12 | 122760 | 23101 |
| PQ | F2 | 0 | parallel | 193.1 | 5718 | 12 | 30547 | 12521 |
| PQ | F2 | 1 | serial | 191.1 | 5610 | 12 | 131671 | 28597 |
| PQ | F2 | 1 | parallel | 193.7 | 5742 | 13 | 29179 | 12073 |
| PQ | F1+F3 | 0 | serial | 187.3 | 5688 | 11 | — | — |
| PQ | F1+F3 | 0 | parallel | 190.7 | 5772 | 12 | — | — |
| PQ | F2+F1+F3 | 0 | serial | 179.3 | 6009 | 7 | 138467 | 63553 |
| PQ | F2+F1+F3 | 0 | parallel | 173.3 | 6434 | 12 | 34606 | 7174 |
| HLG | F2 | 0 | serial | 74.8 | 14269 | 13 | 150083 | 68311 |
| HLG | F2 | 0 | parallel | 75.0 | 15137 | 13 | 36769 | 14694 |
| HLG | F2+F1+F3 | 0 | parallel | 68.8 | 16074 | 12 | 38266 | 24438 |
| SDR | F2 | 0 | serial | 276.8 | 3968 | 3 | 1114183 | 150103 |
| SDR | F2 | 0 | parallel | 284.7 | 3809 | 9 | 339577 | 54961 |
| SDR | F2+F1+F3 | 0 | parallel | 279.6 | 3927 | 4 | 356050 | 164265 |

PQ F2 parallel vectorscope median stays ~4× below serial while staging throughput remains within ~2% of the F1+F3 baseline. HLG F2+F1+F3 parallel staging is ~3–6% below serial with ~1.5 ms higher staging p95 (slow case, same order as histogram). SDR F2 dominates scope time because of per-pixel SDR→PQ derivation; parallel still cuts vectorscope median ~3.3× on repeat 0.

**Policy:** keep `min(4, hc/2)` workers and the 128-row / 512×512 cutoffs. No full-frame 4K case was slower than serial; contention does not argue for lowering the cap on this host.