# SDL3 HDR review follow-up (base b6aa596)

Worktree: `video-compare-sdl3-hdr-review-fixes` on `fix/sdl3-hdr-review-20261210`. Target: `feature/sdl3-hdr`.

## Verification matrix (this machine)

| Surface | Command | Result |
|---------|---------|--------|
| Full build | Same prefix, `make -j4 SDL3_PREFIX=/tmp/video-compare-sdl3-prefix USE_PKG_CONFIG=1` | **PASS** (final integrated c82b46a) |
| Unit and smoke checks | `PKG_CONFIG_PATH=/tmp/video-compare-sdl3-prefix/lib/pkgconfig:$PKG_CONFIG_PATH make -j4 SDL3_PREFIX=/tmp/video-compare-sdl3-prefix USE_PKG_CONFIG=1 check` | **PASS** (2026-12-10, final integrated c82b46a) |
| `make integration` | Same prefix | **PASS** (2026-12-10, final integrated c82b46a) |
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
| Lazy waveform worker | **Fixed** | Constructor and generic waveform start no longer create the native worker; first valid submit does. Regression `test_hdr_scope_manager_lifecycle` covers idle/invalid/valid submission (`c82b46a`). |
| Result-age policy while playing (`playing_max_result_age_us`) | **No change** | Gate exists in `hdr_native_scope_acceptance.cpp`; production sets `0` to avoid dropping results under worker latency (`scope_manager_native_hdr.cpp:231`). Needs measured stale-frame evidence before enabling |
| Redundant paused submissions | **No change** | `force_paused_submit` on pause edge and forward step pairs with `clear_native_hdr_waveform_preview`; covered by `tests/test_hdr_native_scope_acceptance.cpp` |
| HLG concern | **No change (false positive)** | Per review directive |
| Adaptive HDR difference scale cache | **Rejected after review** | Candidate `227eb43` in the isolated perf branch uses PTS:filter-generation identity, which can collide across different inputs. Existing split-cache tests demonstrate this. Correctness outweighs modest measured gain. |
| FP16 ROI staging, batch PQ, contention | **Deferred** | No measured native end-to-end benefit or pixel-equivalence proof; do not change defaults. |

## Commits (this branch, after b6aa596)

1. `a36682e` — failing regression test for clear_preview stale texture
2. `cc85573` — clear_preview invalidates `valid_texture_`
3. `323c67b` — persistent HDR/EDR display warning + `NativeHdrStatus::display_output_may_clip()`
4. `222e269` — audit log (`docs/SDL3_HDR_REVIEW_AUDIT.md`)
5. `11093b6` — HDR warning HUD cache lifecycle + review fix round (after `222e269`)
6. `c82b46a` — lazy native HDR waveform worker and lifecycle regression

## Performance investigation

CPU synthetic RGB48 microbench, seven runs, medians, SDL 3.4.20 build, no native HDR GPU measurements. Independent investigator: fixed difference 1080p 2.84 ms; adaptive 3.59 ms; estimate alone ~0.60 ms (1080p), ~0.64 ms (4K). Candidate perf worker baseline 3.57 ms per adaptive upload; cached repeat 3.20 ms (about 10% on this microbench only). Rejected because same-key different-input frames can reuse stale scaling and transfer changes were not part of the key. No cache code included. PQ waveform 1080p ~13 ms; 4K ~40 ms versus ~37 ms with eight row slices. Native HDR FP16 full 4K canvas is ~63 MiB; tighter ROI staging could reduce host allocations, but GPU upload or playback gain was not established. Enqueue cost <=13 us. No evidence justifies changing result-age defaults or paused-submit policy.

## Open native hardware qualification

On real HDR-capable macOS Metal and Windows D3D11 outputs, verify PQ/PQ, HLG/HLG, SDR/HDR (including HLG/PQ), subtraction and HDR PNG export. Test monitor changes, HDR/EDR off/on, device reset, narrow and high-DPI windows, paused seeking and switching input, waveform close/reopen, and 4K playback/scope cadence. The Linux tests use software/SDR paths and do not establish native HDR output correctness or performance.

Final independent read-only review of `b6aa596..c82b46a`: no blockers; identified remaining native Display-level event/paused-paint coverage gap. Final combined build, 43 check invocations and full integration suite passed (exit 0).
