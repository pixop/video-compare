# HDR BT.2020 vectorscope CPU benchmark

Run after building `tests/test_hdr_vectorscope`:

```bash
make tests/test_hdr_vectorscope SDL3_PREFIX=/tmp/video-compare-sdl3-prefix
./tests/test_hdr_vectorscope
```

GCC vectorization check on the production projection loop (`project_rgb_unit_to_flat_index` batch in `hdr_vectorscope.cpp`):

```bash
g++ -Ofast -std=c++14 -Isrc -Ithird_party -c src/hdr_vectorscope.cpp -fopt-info-vec-optimized 2>&1 | rg 'project_rgb|vectorized'
```

Record compiler version, `OPTFLAGS`, host CPU, warmups, and median/spread for serial (`accumulate_pane_vectorscope_scalar_baseline`) versus parallel (`accumulate_pane_vectorscope_optimized`) on paired 3840×2160 PQ/HLG frames, including a neutral collision case and F1+F2+F3 contention proxy (same methodology as `docs/benchmark_hdr_histogram.md`).