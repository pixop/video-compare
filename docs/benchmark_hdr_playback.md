# Native HDR playback review

Reviewed against `06edbb1` on 2026-12-21. The largest measured CPU gain was in adaptive PQ subtraction. The largest open question is frame pacing on Windows D3D11 and macOS Metal. The Linux tests below do not exercise a native HDR swapchain.

## Correctness findings

- **Video brightness depended on the system SDR setting.** [SDL 3.4.20 multiplies the draw scale by the target SDR white point](https://github.com/libsdl-org/SDL/blob/release-3.4.20/src/render/SDL_render.c#L844-L887). The application already encodes absolute scRGB. An offscreen white point of 2 doubled linear video levels. The video and magnifier now use the reciprocal scale, then the HUD returns to SDL's default. Display changes and renderer resets refresh the white point. The offscreen test checks highlights above 1, a negative channel, opaque alpha, a filter change and a partial update.
- **Limited RGB could be mislabeled as full range.** With libswscale 7.5.100, RGB48 black and white remained at 4096 and 60160. The native converter now expands explicitly limited RGB after swscale, clamps out-of-range values and checks the converted row count. The tests cover range changes, padding, scaled planar 10-bit RGB, full-range RGB and YUV.
- **Scope bounds were inconsistent.** A custom horizon could extend outside the canvas before a batch read. F1 and F2 now count pixels within a single clipped rectangle, excluding native-fit padding. F1 uses an 8 KiB table to narrow the bin search and retains the original floating-point thresholds and tie rules.

## Changes in the frame loop

- One streaming texture handles both sampling modes. At 3840×2160 this removes a nominal 63.3 MiB FP16 texture in split mode, twice that in stacked mode. HDR also skips a 47.5 MiB SDR difference buffer. These sizes describe requested allocations. Resident memory depends on the backend.
- SDL flushes [queued draws that reference a texture before changing it](https://github.com/libsdl-org/SDL/blob/release-3.4.20/src/render/SDL_render.c#L346-L354). The app now finishes both uploads before drawing. A full split refresh uses one lock. Ordinary video converts both halves in one worker dispatch. Opaque video skips blending.
- Workers write rows directly into SDL's buffer using the pitch returned by `SDL_LockTexture`. SDL calls stay on the main thread. This removes an additional 63.3 MiB application buffer and CPU copy for a full 4K frame when the lock succeeds. [D3D11 still maps a staging texture](https://github.com/libsdl-org/SDL/blob/release-3.4.20/src/render/direct3d11/SDL_render_d3d11.c#L1755-L1876) and [Metal still allocates a shared buffer](https://github.com/libsdl-org/SDL/blob/release-3.4.20/src/render/metal/SDL_render_metal.m#L1037-L1111). Failed locks fall back to `SDL_UpdateTexture`. The existing `VIDEO_COMPARE_HDR_ROI_STAGING=1` option forces tight staging and separate region uploads.
- Split video reuses unchanged prefixes and suffixes during playback and pause. Moving one column with unchanged 4K frames writes 17,280 bytes. Frame identity includes the frame pointer and metadata key. Subtraction bypasses this cache because it depends on both inputs.
- FP16 packing keeps truncation toward zero and signed subnormals. Adaptive subtraction resolves PQ and HLG lookup tables outside the pixel loop and still estimates the 99th percentile over both frames. A separate randomized comparison against the baseline matched all 67,896,576 output bytes per compiler with GCC and Clang, including all four difference modes.

## Measurements

Linux x86-64, Intel Core i7-13700K, GCC 13.3 `-Ofast -std=c++14`, SDL 3.4.20, SDL_ttf 3.2.2. The 50/50 split uses two synthetic 3840×2160 RGB48 ramps, 24 row workers, three warmups and 31 timed samples per case. Each cell gives **median / p95 in milliseconds**. Lower is better.

| CPU conversion | Baseline | Updated | Median reduction |
|---|---:|---:|---:|
| PQ video | 2.797 / 2.980 | 2.503 / 2.682 | 10.5% |
| HLG video | 6.273 / 6.696 | 5.641 / 6.096 | 10.1% |
| PQ adaptive luma difference | 8.230 / 9.024 | 3.504 / 3.937 | 57.4% |
| HLG adaptive luma difference | 14.727 / 15.346 | 10.789 / 12.215 | 26.7% |

The CPU table uses the median of each statistic over five runs per build, alternating which build went first. The same fixture called the baseline's two `stage_region` passes with a shared buffer, then the updated build's `convert_split`. No decode, display upload or presentation is included.

| Updated converter plus offscreen SDL | One staged update | One direct lock |
|---|---:|---:|
| PQ video | 16.646 / 22.341 | 7.053 / 8.774 |
| HLG video | 19.821 / 22.233 | 10.393 / 10.905 |
| PQ adaptive luma difference | 17.623 / 22.136 | 8.324 / 10.015 |
| HLG adaptive luma difference | 24.857 / 26.333 | 15.604 / 18.625 |

The second table isolates the upload choice with the same updated converter on both sides. Each sample includes conversion, a 4K upload, a draw to a 1×1 linear target and synchronous readback. The paths alternate within each run. Each number is the median of that statistic across three runs on Mesa software Vulkan under Xvfb. The results include driver synchronization and exclude full-screen drawing, vsync and panel output. Do not add these times to the CPU table or infer playback FPS.

**Scopes.** With four workers and two full 4K panes, [F1](benchmark_hdr_histogram.md) median time fell from 33.90 to 9.38 ms for PQ and 49.13 to 25.64 ms for HLG. [F2](benchmark_hdr_vectorscope.md) fell from 13.13 to 12.18 ms for PQ/HLG. PQ/SDR took 93.03 ms in this review. A [follow-up benchmark](benchmark_hdr_vectorscope.md#mixed-pq-and-sdr-update) measured 90.67 ms before and 33.95 ms after adding the SDR lookup table. With all scopes open, completed PQ/SDR updates increased from five to seven per eight scheduled intervals. Scope jobs run asynchronously.

## HDR analysis on SDR displays

The 2026-12-26 comparison used the same Linux CPU, compiler, SDL version and 4K
split fixture as above. CPU affinity was limited to eight performance cores
(`0,2,4,6,8,10,12,14`) with 24 row workers. Compare columns within this table.
Each value is the median frame conversion time in milliseconds over eight
alternating runs of each native build or five runs of the new preview at 0 EV.
The benchmark excludes decoding, SDL uploads and presentation.

| 4K CPU conversion | Native FP16 at `84823e2` | Native FP16 with preview support | SDR preview RGB10 |
|---|---:|---:|---:|
| PQ video | 3.489 | 3.486 | 5.169 |
| HLG video | 8.515 | 8.398 | 9.181 |
| PQ adaptive luma difference | 4.812 | 4.758 | 5.702 |
| HLG adaptive luma difference | 14.802 | 14.916 | 15.128 |

For ordinary SDR playback a separate harness timed `Display::possibly_refresh`
with 1920×1080 inputs, a 960×540 split view, SDL software rendering and vsync
disabled. Each run used 10 warmups and 101 samples. The 8-bit medians fell into
two groups in short runs, so that comparison was extended to 80 pairs.

| SDR video | Run pairs | Before median / p95 (ms) | After median / p95 (ms) |
|---|---:|---:|---:|
| 8-bit | 80 | 0.973 / 1.033 | 0.972 / 1.033 |
| 10-bit | 8 | 7.918 / 8.178 | 7.938 / 8.183 |

Across 648 combinations of transfers, primaries, platform white levels and
difference modes, the two builds produced identical FP16 bytes. The preview
matched the scalar reference to within one code value for 8-bit and 10-bit
textures. Physical HDR presentation still needs verification on Metal and D3D11.

## Reproduce

With the pinned SDL libraries configured, run from the project root. Setting `SDL34_SOURCE` to the SDL 3.4.20 checkout also enables the source audit.

```sh
make -j4 all check
make integration
HDR_UPLOAD_BENCH=1 ./tests/test_hdr_playback
HDR_PREVIEW_BENCH=1 ./tests/test_hdr_playback
./tests/test_hdr_luminance_histogram --benchmark
./tests/test_hdr_vectorscope --benchmark
./tests/test_hdr_vectorscope --contention

# Choose one backend. Omit HDR_UPLOAD_BENCH for readback checks alone.
HDR_TEST_RENDERER=metal HDR_UPLOAD_BENCH=1 ./tests/test_hdr_playback
HDR_TEST_RENDERER=direct3d11 HDR_UPLOAD_BENCH=1 ./tests/test_hdr_playback.exe
HDR_TEST_RENDERER=vulkan HDR_UPLOAD_BENCH=1 xvfb-run -a ./tests/test_hdr_playback
```

## Next checks on native hardware

1. Compare frame intervals and missed presents for 4K60 PQ, HLG and mixed inputs, first in split view and then stacked. Repeat with subtraction, magnification and all three scopes. Record the renderer, GPU, refresh rate and HDR settings.
2. While paused on known patches, vary SDR brightness, switch displays, change filtering with **T** and save a composite with **F**. Compare the video region against the source reference independently of the HUD. Verify slider reversals, input swaps and renderer reset.
3. If magnification still stalls, profile the synchronous `SDL_RenderReadPixels` in the zoom path. For mixed scopes, profile the SDR-to-PQ transform before changing the worker budget or approximating transfer functions.
