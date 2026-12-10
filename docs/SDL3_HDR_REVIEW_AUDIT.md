# SDL3 HDR review follow-up (base b6aa596)

Worktree: `video-compare-sdl3-hdr-review-fixes` on `fix/sdl3-hdr-review-20261210`. Local commits only.

## Verification matrix (this machine)

| Surface | Command | Result |
|---------|---------|--------|
| Full unit/integration tests | `SDL3_PREFIX=/tmp/video-compare-sdl3-prefix PKG_CONFIG_PATH=/tmp/video-compare-sdl3-prefix/lib/pkgconfig:$PKG_CONFIG_PATH make -j4 SDL3_PREFIX=$SDL3_PREFIX USE_PKG_CONFIG=1 check` | **PASS** (2026-12-10, after HDR warning fix round) |
| `make integration` | Same prefix | **PASS** (2026-12-10, after HDR warning fix round) |
| `test_hdr_native_display_warning` | Same prefix | **PASS** — `HudTextCache` wrap + `display_output_may_clip()` via production types |
| `test_hdr_scope_resize` (clear_preview regression) | Same prefix, target `tests/test_hdr_scope_resize` | **FAIL** before fix, **OK** after `cc85573` |
| Interactive `--hdr` on Linux | N/A | Expected startup fail per `hdr_output::require_viable_native_hdr_output` |
| macOS Metal HDR output | N/A locally | Requires hardware; see `docs/HDR_STATUS.md` |
| Windows D3D11 HDR output | N/A locally | Requires hardware; SDL source audit via `SDL34_SOURCE` when set |
| Paused static HDR warning without endless repaint | Not automated | **Inferred** — removed `timer_based_update_performed_` latch; warning survives on last presented frame when `possibly_refresh` skips (same as other static HUD) |

## Finding dispositions

| Finding | Disposition | Evidence |
|---------|-------------|----------|
| `HdrWaveformPresentation::clear_preview()` leaves `valid_texture_` true; stale waveform after pause-edge clear | **Fixed** | Regression in `tests/test_hdr_scope_resize.cpp`; root cause `texture_for_present` returned old texture when `pending_rgb_` empty; fix sets `valid_texture_ = false` in `clear_preview()` (`cc85573`) |
| HDR/EDR disabled warning transient (4s fade toast) | **Fixed** | `set_pending_message` on `SDL_EVENT_WINDOW_HDR_STATE_CHANGED` only showed fading overlay; now `hdr_output::kNativeHdrDisplayInactiveWarning` + `NativeHdrStatus::display_output_may_clip()` drive a top HUD banner via `render_native_hdr_display_warning()` until display HDR is active again |
| HDR warning lifecycle (`323c67b` review on `222e269`) | **Fixed** | Warning uses `HudLabel::NativeHdrDisplayWarning` + `HudTextCache` (cleared on `clear_hud_text_caches()` / font rebuild / `SDL_EVENT_RENDER_DEVICE_RESET`); no separate texture teardown; no `timer_based_update_performed_` latch; narrow width via `TTF_RenderText_Blended_Wrapped` |
| Oversized `Display`; domain types | **Partial (minimal)** | Shared warning string; `display_output_may_clip()` used in `render_native_hdr_display_warning()`; no broad `Display` split (Laziness Protocol) |
| Lazy waveform worker | **No change** | Worker already started on first submit (`ensure_native_hdr_waveform_worker` in `scope_manager_native_hdr.cpp`) |
| Result-age policy while playing (`playing_max_result_age_us`) | **No change** | Gate exists in `hdr_native_scope_acceptance.cpp`; production sets `0` to avoid dropping results under worker latency (`scope_manager_native_hdr.cpp:231`). Needs measured stale-frame evidence before enabling |
| Redundant paused submissions | **No change** | `force_paused_submit` on pause edge and forward step pairs with `clear_native_hdr_waveform_preview`; covered by `tests/test_hdr_native_scope_acceptance.cpp` |
| HLG concern | **No change (false positive)** | Per review directive |
| Performance (cache scaling, FP16 ROI, batch PQ, contention) | **Deferred (not this branch)** | Prior worker did not implement perf fixes here; follow-up belongs on a dedicated perf branch. No regression signal in `make check` / `make integration` on this branch |

## Commits (this branch, after b6aa596)

1. `a36682e` — failing regression test for clear_preview stale texture
2. `cc85573` — clear_preview invalidates `valid_texture_`
3. `323c67b` — persistent HDR/EDR display warning + `NativeHdrStatus::display_output_may_clip()`
4. `222e269` — audit log (`docs/SDL3_HDR_REVIEW_AUDIT.md`)
5. `7e6814b` — HDR warning HUD cache lifecycle + review fix round (after `222e269`)