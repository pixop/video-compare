# HDR BT.2020 vectorscope CPU benchmark (pending)

Follow the methodology in `docs/benchmark_hdr_histogram.md`. Collect serial versus RowWorkers accumulation on 3840×2160 PQ/HLG panes, neutral high-collision case, and F1+F2+F3 contention with concurrent FP16 staging after the orchestrator lands this feature.

## Compiler check (g++ 13.3.0, `-Ofast`, x86_64)

`project_rgb48_span_to_bin_indices` (Table 6 projection, separated from scatter) did not vectorize: interleaved RGB48 loads and 64-bit divisions in bin mapping. `scatter_bins` remains scalar by design. Revisit with structure-of-arrays staging or measured fixes if playback contention requires it.