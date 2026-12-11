# SDL3 HDR review follow-up (base ff4b8f99, merged PR #177)

Worktree: orchestrator-managed on `feature/sdl3-hdr` parent `ff4b8f99e291521db5991d96c8ec51d81368e91a`.

All timings below are **synthetic CPU** on Linux (g++ `-Ofast`, SDL **3.4.20** prefix) unless labeled otherwise. **Native HDR GPU/playback** on macOS Metal / Windows D3D11 is **not measured here**.

## Verification matrix (2026-12-11, host Linux 6.14)

| Surface | Command | Result |
|---------|---------|--------|
| Pinned SDL build | `bash scripts/build_sdl3_prefix.sh /tmp/vc-sdl3-3420` | **PASS** — SDL 3.4.20 + SDL3_ttf 3.2.2 |
| Full build | `PKG_CONFIG_PATH=/tmp/vc-sdl3-3420/lib/pkgconfig:$PKG_CONFIG_PATH make -j4 SDL3_PREFIX=/tmp/vc-sdl3-3420 USE_PKG_CONFIG=1` | **PASS** (replacement head after PR #177 + review follow-up) |
| Unit/smoke | Same env, `make check` | **PASS** (exit 0, 2026-12-11) |
| Integration | Same env, `make integration` | **PASS** (exit 0, 2026-12-11) |
| macOS integration CI | `.github/workflows/integration.yml` `integration-macos` | **Not run on this host** — job uses single Homebrew `sdl3`/`sdl3_ttf` (no workspace SDL prefix); see CI note below |
| Interactive `--hdr` on Linux | N/A | Expected startup fail per `hdr_output::require_viable_native_hdr_output` |
| macOS Metal HDR output | N/A locally | **Open native hardware qualification** (see below) |
| Windows D3D11 HDR output | N/A locally | **Open native hardware qualification**; optional SDL source audit via `SDL34_SOURCE` |

Env for reproducibility: `PKG_CONFIG_PATH=/tmp/vc-sdl3-3420/lib/pkgconfig:$PKG_CONFIG_PATH`, `SDL3_PREFIX=/tmp/vc-sdl3-3420`, `USE_PKG_CONFIG=1`, `LD_LIBRARY_PATH=/tmp/vc-sdl3-3420/lib` for bench binaries.

## Finding dispositions

| Finding | Disposition | Evidence |
|---------|-------------|----------|
| PR #177: `clear_preview` stale waveform | **Fixed (shipped in ff4b8f99)** | `tests/test_hdr_scope_resize.cpp` |
| PR #177: persistent HDR/EDR inactive HUD warning | **Fixed (shipped in ff4b8f99)** | `tests/test_hdr_native_display_warning.cpp` |
| PR #177: lazy native HDR waveform worker | **Fixed (shipped in ff4b8f99)** | `tests/test_hdr_scope_manager_lifecycle.cpp` |
| Adaptive HDR white-delta cache (`227eb43` key-only) | **Rejected** | `KeyOnlyAdaptiveWhiteDeltaCache` + `tests/test_hdr_difference_scale_cache.cpp` proves equal PTS/generation keys collide across inputs; **not wired into Display** |
| Safe adaptive cache (`AdaptiveWhiteDeltaCache`: `AVFrame*` + keys + TRC/primaries + settings) | **Rejected (not shipped)** | Same test file: correctness holds, but `HDR_DIFF_BENCH` shows estimate ~0.6 ms vs adaptive upload ~30–190 ms (1080p/4K); safe repeat-upload gain &lt;1% — not material |
| FP16 full-canvas staging (`video_width_×video_height_×4` × 2 bytes) | **Documented (default)** | Default path unchanged; full 4K canvas ≈ **66 355 200** bytes regardless of ROI extent; grown capacity does not shrink on smaller ROIs until dimension reset (`display.cpp` + `tests/test_hdr_native_upload_staging.cpp`) |
| FP16 ROI-tight staging (`VIDEO_COMPARE_HDR_ROI_STAGING=1`) | **Deferred (opt-in only)** | Pixel-equivalence + SDL upload-row tests PASS after `fp16_texture_element_offset` fix (PR #178 had double ÷`sizeof(uint16_t)`); centered quarter 4K tight **16 588 800** bytes; production right-split tight **33 177 600** bytes; `HDR_UPLOAD_BENCH` medians **5.881 ms** vs **5.887 ms** (inherited CPU, 2026-12-10) — allocation reduction only, not throughput |
| PQ waveform row slices / batching | **No default change** | `HDR_WAVEFORM_BENCH=1` on `tests/test_hdr_luminance_waveform.cpp`, 7-run medians/min/max (sorted extrema); `test_row_slice_bitmap_parity` unchanged; 4K PQ serial **54.17 ms**, slices8 **52.78 ms**; 1080p PQ serial **18.07 ms**, slices8 regresses to **22.34 ms** (inherited CPU, 2026-12-10) |
| `Display` decomposition | **Partial** | `hdr_output::layout_inactive_display_warning` extracted; `render_native_hdr_display_warning` uses shared layout; no broad `Display` split |
| `playing_max_result_age_us` while playing | **No change** | Production `0` in `scope_manager_native_hdr.cpp`; extended `tests/test_hdr_native_scope_acceptance.cpp` shows nonzero age would drop stale rasters while `0` keeps 200 ms-late results |
| Paused `force_paused_submit` + preview clear | **No change** | Regression coverage extended for pause-edge submit gate; production policy retained |

## Performance tables (synthetic CPU, 7-run median unless noted)

### HDR adaptive difference (`HDR_DIFF_BENCH=1 ./tests/test_hdr_difference_scale_cache`)

| Workload | estimate_white_delta (ms) | adaptive upload (ms) | safe-cached upload (ms) |
|----------|---------------------------|----------------------|-------------------------|
| 1080p PQ | 0.648 | 42.471 | 42.439 |
| 4K PQ | 0.670 | 172.207 | 171.647 |
| 1080p HLG | 0.793 | 47.883 | 47.858 |
| 4K HLG | 0.845 | 189.852 | 190.418 |
| 1080p SDR (BT.709) | 0.534 | 29.447 | 29.324 |
| 4K SDR | 0.606 | 121.155 | 125.739 |

Legacy fixed-gain 1080p row-write–only baseline (PR #177 audit): ~2.84 ms fixed vs ~3.59 ms adaptive; estimate alone ~0.60 ms.

### PQ/HLG waveform hstack (`HDR_WAVEFORM_BENCH=1 ./tests/test_hdr_luminance_waveform`)

| Resolution | Transfer | serial (ms) | slices8 (ms) |
|------------|----------|-------------|--------------|
| 1920×1080 | PQ | 18.07 | 22.34 |
| 1920×1080 | HLG | 25.96 | 22.94 |
| 3840×2160 | PQ | 54.17 | 52.78 |
| 3840×2160 | HLG | 78.39 | 61.11 |

Default `HDR_WAVEFORM_ROW_SLICES` unchanged (serial). Slices help some 4K HLG cases; 1080p often regresses.

### FP16 upload staging (`HDR_UPLOAD_BENCH=1 ./tests/test_hdr_native_upload_staging`)

Allocation (not throughput):

| Scenario | Host bytes | Notes |
|----------|------------|-------|
| 4K canvas (any ROI, default staging) | 66 355 200 | `video_width_×video_height_×4×2` |
| 4K centered 1920×1080 ROI, tight | 16 588 800 | quarter area |
| 4K right-split ROI 1920×2160, tight | 33 177 600 | `Display::upload_native_hdr_region` sizing path |

CPU convert medians (inherited 2026-12-10, 7-run): full canvas **5.881 ms** vs tight quarter **5.887 ms** — no default change.

Enable tight staging in app: `VIDEO_COMPARE_HDR_ROI_STAGING=1` (off by default).

### macOS integration CI (infrastructure vs product)

PR #178 `f63d1e4` built a workspace SDL prefix while Homebrew libs remained on the link path, loading **two** SDL3 versions in one process; `test_hdr_native_display_warning` failed with an invalid wrapped surface. **Fix:** keep the base job on one Homebrew `ffmpeg` + `sdl3` + `sdl3_ttf` stack; set `HOMEBREW_NO_AUTO_UPDATE` / `HOMEBREW_NO_INSTALL_CLEANUP` to avoid brew timeouts; **do not** set `SDL3_PREFIX` on macOS integration.

## Regression tests added (this pass)

- `tests/test_hdr_difference_scale_cache.cpp` — key-only collision, safe-cache identity, optional `HDR_DIFF_BENCH`
- `tests/test_hdr_native_upload_staging.cpp` — ROI pixel equivalence (PQ/HLG/SDR-in-HDR, difference, right-split 4K, vstack-bottom ROI); per-row SDL upload view vs full canvas; halved-offset regression guard; split buffer bytes; grow-only capacity
- `tests/test_hdr_native_scope_acceptance.cpp` — result-age gate simulation, pause-edge submit policy
- `tests/test_hdr_native_display_warning.cpp` — `layout_inactive_display_warning` centering
- `tests/test_hdr_luminance_waveform.cpp` — bench protocol: 1080p+4K, 7-run median/min/max

## Open native hardware qualification

On real HDR-capable **macOS Metal** and **Windows D3D11** outputs: PQ/PQ, HLG/HLG, SDR/HDR mixes, subtraction, HDR PNG export; monitor/HDR toggle; device reset; DPI; paused seek/input swap; waveform close/reopen; 4K playback/scope cadence. Linux software tests do **not** qualify native HDR output correctness or GPU upload performance.

## Limitations

- Synthetic CPU numbers in performance tables are from the PR #178 investigation unless re-run on 2026-12-11 (`make`/`check`/`integration` only on this head).
- Microbenches exercise CPU conversion/waveform raster only; they do not model SDL GPU upload, vsync, or panel HDR tone mapping.
- ROI staging reduces host allocation when enabled but did not reduce measured CPU conversion time on this host.
- Safe white-delta cache is implemented for audit/tests only; production `render_hdr_difference_region` still calls `estimate_white_delta_nits` each upload in adaptive modes.