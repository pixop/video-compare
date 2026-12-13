# HDR BT.2020 vectorscope CPU benchmark

## Command

```bash
make tests/test_hdr_vectorscope
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention
```

`--benchmark` and `--contention` modes are added in the same style as `docs/benchmark_hdr_histogram.md` (orchestrator runs on delivery hardware).

## Vectorization evidence (g++ 13.3.0, `-Ofast`, x86_64)

```bash
g++ -Ofast -std=c++14 -Isrc -Ithird_party $SDL3_CFLAGS -fopt-info-vec-optimized -c -o /tmp/hdr_vectorscope_vec.o src/hdr_vectorscope.cpp 2>&1 | rg 'hdr_vectorscope.cpp:.*project_batch|loop vectorized'
```

On Ubuntu 13.3.0 (`g++ -Ofast`, x86_64) the BT.2020 projection loop in `project_batch_cb_cr_floats` (`src/hdr_vectorscope.cpp` ~line 185) reports `loop vectorized using 16 byte vectors` (and an 8-byte epilogue). The uint16 gather loop above it stays scalar. The **collision-safe bin increment** (`increment_bins_from_indices` / `round_batch_cb_cr_to_indices`) stays scalar.