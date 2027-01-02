# PixVQA integration for the SDL3 HDR release

**Status — Proposed for review.** This document describes the intended interface and acceptance criteria. The commands below are examples for the planned release. The experiments implement only part of this design. See the [CLI contract](#user-facing-contract), [acceptance scenario](#ten-second-acceptance-scenario) and [decisions for review](#delivery-and-approval).

## Release decision

Ship **M1–M6 and M8**. Keep the existing built-in metrics as the default. A user with PixVQA installed should be able to request HDR full-reference and no-reference scores together with one option.

```sh
video-compare --hdr --metrics auto,nr reference.mkv encode.mkv
```

Press **M** to inspect the displayed pair, **Ctrl+M** to score the synchronized buffer or **Alt+M** to capture the next ten seconds. Report results in the console, show progress in the player and offer CSV and JSON export. Built-in scoring keeps its existing dependencies. PixVQA's native CPU path requires no Python or GPU.

Full-reference metrics compare the aligned pictures. No-reference (NR) metrics score each selected picture independently. Both use the existing two-input or multiple-rendition player. The scores describe the filtered comparison pictures, so decoding, alignment, scaling, color conversion and cropping can affect them.

| Milestone | Outcome | Depends on |
|---|---|---|
| [M1](#m1--client-worker-and-protocol) | Optional backend, four CLI arguments, versioned frame and stream protocol, SDR proof and device discovery | Existing experiments |
| [M2](#m2--color-geometry-and-pu21) | Full-precision analysis, content bounds, PU21 and a tested HLG-to-PQ transform | M1 |
| [M3](#m3--cvqa-hdr-no-reference-assessment) | Independent CVQA-HDR scores on SDR, PQ and qualified HLG renderings | M1–M2 |
| [M4](#m4--buffer-timed-capture-and-qcs) | Chronological buffer analysis, bounded timed capture and Quality Consistency Score (QCS) | M1–M3 |
| [M5](#m5--simplevqa-vmaf-and-xpsnr) | SimpleVQA, SDR and HDR VMAF including high frame rates, and XPSNR | M2–M4 |
| [M6](#m6--reporting-controls-and-export) | Progress, cancellation, attributed results, export and user documentation | M1–M5 |
| [M8](#m8--qualification-and-distribution) | Reproducible installations, parity, performance and platform qualification | Start fixtures in M1, close after M6 |

**Deferred.** M7 remains the optional F4 timeline, graph and click-to-seek interface. Retain the timestamps needed for it in M6. Defer ColorVideoVDP, HDR-ChipQA, QCS over multiple SimpleVQA windows, whole-file batch analysis, Core ML, ROCm and DirectML. Evaluate shared memory only if profiling identifies pipe transfer as the limiting cost.

## Starting point

| Repository | Baseline and integration strategy |
|---|---|
| video-compare | Work from `feature/sdl3-hdr` (reviewed at `d657d72`), 93 commits ahead of the client experiment. Integrate with the current HDR analysis, playback and ownership code. |
| Client experiment | Preserve `experiment/pixvqa-ipc` at `b6aa596` and its uncommitted changes. Port the useful parts of `src/pixvqa_ipc_client.*`, `tests/test_pixvqa_ipc_client.cpp` and `docs/PIXVQA_IPC.md`. |
| PixVQA | Preserve `experiment/frame-ipc` at `46ce802` and its uncommitted native and Python workers and tests. Establish a clean development base and port the experiment in reviewable changes. |

The prebuilt FIPC/2 client and native tests passed for SDR, including same-input CLI parity. The CUDA CVQA smoke test passed repetition, swaps and side isolation. The experiment sends RGB24 canvas pixels including padding, rejects HDR and chooses either native scores or CVQA at process launch. Its checksum mode can carry multiple frames, but actual scoring handles only one pair.

The current [HDR analysis path](HDR_STATUS.md) preserves HLG and PQ as tagged RGB48. Both native HDR output and the tone-mapped SDR preview use those frames. PixVQA already ships the PU21 algorithms, QCS accumulator and SDR and HDR VMAF models. The new work connects those capabilities to the interactive comparison timeline.

**Verified standalone baseline.** The prebuilt PixVQA CLI passed `scripts/test_vmaf_hdr_auto_params.py`. Two-frame synthetic PQ trials at 1920×1080 and 3840×2160, each at 30/1 and 60000/1001 fps, selected the expected four HDR model files and returned both VMAF and PU21-PSNR QCS. This verifies model selection and result availability. RGB48 conversion accuracy and temporal IPC parity still need M5 tests.

**Reference-order risk.** The existing [SDR call site](../src/display.cpp) passes `left_crop, right_crop` to [VMAFCalculator::compute](../src/vmaf_calculator.cpp), whose parameters are `distorted_frame, reference_frame`. The prototype uses left as reference. Keep the existing built-in call intact for compatibility. Use named reference and test roles for PixVQA and display both directions explicitly when reporting both. Cover the difference with an asymmetric fixture. Review any change to the historical built-in result separately.

## User-facing contract

### Four new video-compare arguments

| Argument | Contract |
|---|---|
| `--metrics LIST` | Comma-separated presets and metric names. Default `builtin`. Any PixVQA selection enables the external backend. |
| `--metrics-options SETTINGS` | Colon-separated `key=value` settings. Keep model files, Python paths and runtime configuration in PixVQA. |
| `--qcs-range RANGES` | Comma-separated `metric=lower:upper` pairs. Use PixVQA's defaults for omitted metrics. |
| `--pixvqa PATH` | Override the executable. Implies `--metrics auto` only when no metric selection was supplied. Otherwise discover `pixvqa` on PATH when required. |

The experimental `--pixvqa-metrics` becomes `--metrics`. Use `builtin,pu21` for side-by-side reporting. Existing `--libvmaf-options` applies only to built-in VMAF. Keep existing `--hdr`, `--hdr-gain`, `--hlg-peak-nits`, `--sdr-white-nits` and `--frame-buffer-size` semantics. A saved `-o/--options-file` profile accepts the same four arguments.

| Preset | Expansion for the requested analysis |
|---|---|
| `builtin` | Existing M behavior including SDR PSNR, SSIM and VMAF or HDR PQ-luminance PSNR and SSIM. Frame only. |
| `auto` | SDR pair → `psnr,ssim,msssim,vmaf`. HDR pair → `pu21,vmaf`. Include VMAF only when its input contract is met. No learned models. |
| `nr` | `cvqa-hdr-nr` on eligible sides. Add `simplevqa` for sufficiently long SDR sequences. |
| `pu21` | `pu21-psnr,pu21-ssim,pu21-msssim` on qualified HDR comparisons. |
| `all` | All applicable PixVQA metrics in the release table, including learned metrics and temporal XPSNR. |

Expand presets per request after resolving actual post-filter transfers, geometry, sample timing and capabilities. With `--hdr`, an SDR/SDR pair still uses SDR metrics. For a mixed SDR/HDR pair, use built-in PQ luminance when requested and evaluate NR per side. Qualify mixed full-reference PU21 separately against a common BT.2020 display-light reference before enabling it. Explain when no full-reference metric fits and suggest `builtin`. Never classify HDR from bit depth alone or silently use an SDR preview as an HDR input.

| PixVQA metric names | SDR | PQ | HLG | Frame | Sequence | QCS basis |
|---|---|---|---|---|---|---|
| `psnr`, `ssim`, `msssim` | Yes | Yes | Yes | Yes | Yes | Each pair, matching sample domain |
| `xpsnr` | Yes | Yes | Yes | — | Yes | Each pair with temporal history |
| `pu21-psnr`, `pu21-ssim`, `pu21-msssim` | — | Yes | Yes | Yes | Yes | Each pair in display light |
| `vmaf` | SDR model | HDR model | Via PQ¹ | Estimate | Yes | Flushed frame scores |
| `cvqa-hdr-nr` | Yes | Yes | Via PQ¹ | Estimate | Yes | Calibrated midpoint samples per side |
| `simplevqa` | Yes | — | — | — | Pooled | None |

¹ HLG rendering must pass separate validation for each model. Advertise the conversion only after that model passes. A PQ/HLG pair can use PU21 directly and HDR VMAF through that validated PQ path.

### Advanced settings

| Key | Accepted values | Default and behavior |
|---|---|---|
| `duration` | Positive finite seconds | `10` for Alt+M |
| `device` | `auto`, `cpu`, `gpu`, `cuda`, `mps` | `auto`, resolved per metric in PixVQA |
| `threads` | Nonnegative integer | `0` for automatic native worker sizing |
| `qcs` | `on`, `off` | `on` for eligible sequences |
| `roi` | `auto`, `visible`, `full` | `auto` uses visible overlap for full-reference and each full valid picture for NR |
| `nr-sides` | `both`, `left`, `right` | `both`, relative to the visual layout when requested |
| `cvqa-interval` | Positive finite seconds | `1` for sequence sampling |
| `preload` | `on`, `off` | `off`. If enabled, asynchronously warm only selected, eligible models. |
| `export` (proposed) | `off`, `csv`, `json`, `both` | `off`. M6 defines file handling. |

```sh
# Preserve built-in behavior
video-compare reference.mp4 encode.mp4

# Inspect both built-in and PixVQA HDR metrics
video-compare --hdr --metrics builtin,pu21 reference.mkv encode.mkv

# Score the right-hand SDR clip with both learned models using Alt+M
video-compare --metrics nr --metrics-options duration=15:nr-sides=right left.mp4 right.mp4

# Custom installation, capture and quality thresholds
video-compare --hdr --pixvqa /opt/pixvqa/bin/pixvqa \
  --metrics pu21,vmaf,cvqa-hdr-nr \
  --metrics-options duration=15:device=auto:cvqa-interval=0.25:preload=on \
  --qcs-range vmaf=80:100,pu21-psnr=35:50,cvqa-hdr-nr=6:9 ref.mkv dist.mkv
```

**Parsing and discovery**

- Apply `video-compare.opt`, explicit `-o/--options-file` files in order, then command-line arguments. Preserve origin while parsing. Later lists replace earlier lists, later settings and ranges override by key. Reject contradictory duplicates within one value. Expand overlapping presets once.
- Reject unknown names, invalid values, nonfinite bounds, `lower >= upper`, explicit ranges on ineligible or unselected metrics and ranges with `qcs=off`. A valid SimpleVQA-only request works with default settings. Skip QCS when no metric qualifies.
- Allow preferences in the automatic file. Only accept an executable override from the command line or explicitly selected file. Resolve to a specific executable using trusted PATH entries, without implicit current-directory search. Launch with an argument vector. Resolve PixVQA's model and interpreter locations from its installation or explicit configuration.
- Print the resolved selection and skipped reasons in verbose mode. An explicitly requested unavailable metric always gets a visible reason. Keep successful metrics and playback available. Never silently replace a score with a built-in value.
- If only `builtin` is selected, keep M available and explain how to enable sequence metrics on Ctrl+M or Alt+M. If a sequence includes `builtin` and PixVQA metrics, report the PixVQA sequence and label the built-in metrics as frame-only.

## Implementation milestones

### M1 — Client, worker and protocol

**video-compare.** Add a typed metrics configuration in [config.h](../src/config.h) and parsing in [main.cpp](../src/main.cpp). Split intent, scheduling and presentation. [Display](../src/display.cpp) emits a request and presents progress. [VideoCompare](../src/video_compare.cpp) owns the job, pairing and frame references. A built-in backend preserves the current calculations and a PixVQA backend owns the async client. Reuse [frame metadata](../src/frame_metadata.h) and the [scope job](../src/hdr_scope_job.h) patterns for immutable references and generation checks. Metrics need every selected sample, so the scope worker's replacement of pending frames is unsuitable.

**PixVQA.** Keep `pixvqa --frame-ipc-worker` as the entry point. Move the experimental header implementation into testable transport and scoring components. Keep the native process alive as coordinator, replacing the NR-only `execvp` branch. It owns model selection, conversions, native meters, QCS and optional persistent Python workers. Submit one logical job for mixed metrics and transmit each needed source region once. Native scoring works without importing Python. A failed model should leave other scores usable.

**FIPC/3 proposal.** Publish a small versioned specification and golden byte fixtures in PixVQA. Consume the same fixtures in both projects. Retain private SDL3 stdin/stdout pipes, binary mode on Windows, bounded control records and length-delimited pixel blocks. Reserve stdout for the protocol and drain or inherit diagnostic stderr. No network service, temporary video files or mandatory client-side ML libraries.

| Exchange | Required information |
|---|---|
| Hello and capabilities | Protocol major/minor, build, wire formats, dimension and byte limits, metric IDs, supported modes, transfers, minimum geometry, model availability, devices, QCS support and skip reasons. Distinguish installed from loaded. |
| Begin and accept | Job ID, frame/buffer/capture mode, requested metrics and settings, side identities, reference order, comparison time base, exact rational rate and confidence, expected count if known. Return the accepted plan or errors before bulk transfer. |
| Frame and acknowledgement | Monotonic index, comparison timestamp and duration, both source timestamps and keys, per-side color and geometry, payload sizes and length-checked packed rows. Allow a single side for NR-only jobs. Bound outstanding bytes and acknowledge consumption. |
| End and results | Final count and time span, progress, per-metric and per-side status, sample records, pooled results, QCS, warnings, model and backend identity. Correlate delayed results by job and sample index. Exactly one terminal job status. |
| Cancel and quit | Acknowledge cancellation, discard unfinished temporal state and release frames. Use graceful shutdown followed by bounded termination and reaping of the complete worker tree. |

- Negotiate before sending pixels. Reject FIPC/2 with an upgrade message. Bound headers, payload products and allocations before reading. Reject malformed, truncated, out-of-order and mismatched records. Handle partial reads/writes, blocked peers and simultaneous progress traffic. Keep checksums as an optional diagnostic outside the scoring path.
- Start lazily unless preloading. Permit one active job and return immediate busy feedback. Separate startup/model-load, transfer inactivity, inference and shutdown deadlines. Pause capture timeouts when waiting for user playback. Never wait on pipes from the SDL thread. Poll completion while paused even if no repaint occurs. After a fatal failure, invalidate that session and allow a fresh request.
- Begin platform work here. Factor CPU/CUDA/MPS discovery and explicit-device behavior into `python/pixvqa_device.py`. Add portable process and installed-resource discovery in PixVQA. Cover Windows binary pipes and Unicode paths, macOS executable discovery and model lookup from an unrelated working directory.

**Exit check.** With PixVQA disabled there is no subprocess, probe, IPC thread or new runtime dependency. A fake worker exercises protocol failures in ordinary CI. A real CPU worker scores a repeated SDR pair after the client releases its original frame references. Missing executable, cancellation and hung-worker tests leave the player responsive and the next request usable.

### M2 — Color, geometry and PU21

1. Capture packed RGB24 or little-endian RGB48 from the comparison pipeline after filters, alignment, range conversion and input gain. Use the same analysis frames on native HDR and SDR preview displays. Record effective transfer, primaries, source matrix and range, actual RGB range, bit depth, active picture, filter generation, gain already applied, SDR white, HLG peak and resolved gamma per side. Exclude pitch padding, overlays, exposure, magnifier and subtraction output.
2. Freeze the visual left as reference, visual right as test and active rendition ID at submission. Use [display readout](../src/display_readout.cpp) and [valid content intersection](../src/hdr_luminance_metrics.h) for the visible crop. `full` uses all overlapping valid content for paired scores and each picture independently for NR. `visible` also crops NR. Carry both rectangles when a job mixes them. Reject empty, too small or incompatible geometry per metric without silently resizing the picture.
3. In PixVQA split `src/pu21.cpp` after display-light reconstruction. Let file and IPC paths share the PU21 encoder, RGB MSE pooling for PSNR, luminance SSIM/MS-SSIM and clipping diagnostics. Feed the RGB path directly in display-linear BT.2020 nits. Compute at the requested resolution. Preserve the built-in PQ-luminance sampling cap only for the existing built-in result.
4. Use [hdr_color.cpp](../src/hdr_color.cpp) and the [joined PQ cutout](../src/png_saver.cpp) as conversion references. Reuse PixVQA's display transform with the resolved per-side levels. For HLG, apply inverse OETF, shared luminance-dependent BT.2100 OOTF and then ST.2084 per component only when PQ is required. Pass video-compare's resolved gamma because the two default formulas differ outside 400–2,000 nits. Preserve native PQ codes. Apply gain once. Cache transformations shared by several metrics.
5. Define and test exact range, matrix, chroma siting, subsampling, rounding and depth for reconstructed YUV. Preserve the SDR prototype's documented BT.709 RGB24 conversion where applicable. Keep high precision through the HDR conversion. Label sample-domain metrics as measured on converted comparison pixels. Only compare matching sample representations. Reject unknown or unsupported color interpretations with a reason.

**Exit check.** Test grayscale ramps, saturated colors, black, highlights, different HLG peaks, gain, SDR whites, odd and padded crops, swaps and multiple right inputs. The 75% HLG neutral patch should produce about 203 nits at a 1,000-nit peak and 138 nits at 600. Changing preview exposure or moving between output modes must leave the submitted samples and scores unchanged.

### M3 — CVQA-HDR no-reference assessment

- Refactor PixVQA's `python/pixvqa_cvqahdr/frame_ipc.py` to share preprocessing, checkpoint/profile verification, deterministic inference, raw sample extraction and calibration with `adapter.py`. Load once per device and model version. Remove the Python per-byte hash from normal runs. Batch sides only when they remain independent examples.
- Score the full valid picture by default. Feed SDR and native PQ through their qualified preprocessing. For HLG, produce the M2 PQ rendering and label it, for example `HLG → PQ, 1000 nits`. Preserve the source and effective transfer separately. A side that cannot be scored must not suppress a valid score on the other side.
- Label M output as a **single-frame estimate**. Keep the experimental B08 MOS conversion out of this release's frame results. The canvas height and SDR proxy from the experiment do not establish the calibration domain. For a sequence, pool raw model outputs then apply the official calibration. Calculate QCS from independently calibrated samples.
- Generalize the CUDA-only IPC path to CPU and qualified accelerators. Use FP32 as the reference. Verify devices with a small real forward pass, track memory, reuse models and allow idle eviction. Return an explicit availability error for missing weights, out-of-memory conditions or unsupported operators.

**Exit check.** Confirm identical-side equality, swaps, one-sided requests, repeatability, batching independence and equivalence to the adapter on identical model inputs. Compare converted HLG against independently rendered PQ fixtures at multiple peaks. Record preprocessing and score differences separately. A mixed job returns both results with the learned environment installed. Without it, the same job returns native scores and a CVQA setup diagnostic.

### M4 — Buffer, timed capture and QCS

**Capture semantics**

| Action | Data selected | Completion |
|---|---|---|
| M | Exactly the pair at the current browsing offset | Single result, no QCS. Give a sequence hint for temporal-only selections. |
| Ctrl+M | Snapshot the current contiguous synchronized buffer for the selected pair, oldest to newest, including frames after the browsing cursor | One traversal regardless of loop direction or repetition. Report actual frame count and time span. |
| Alt+M | Start at the displayed pair. Consume already buffered successors once, then stream newly synchronized pairs until the requested media duration is reached | Use the half-open interval from start to start + duration. Pause suspends capture. If paused or looping, prompt for forward playback when more data is needed. |

**Scheduling and memory**

- Capture in `VideoCompare` at the synchronized comparison step, before UI refresh throttling. The existing per-side deques are newest-first and catch-up can replace a front frame. Track a finalized pairing record with source keys, comparison PTS, effective time shift and filter generation. Never infer alignment from equal indexes alone. Preserve genuine held frames at distinct comparison times. Ignore repeated draws of the same comparison instant.
- Freeze ROI, side order, rendition and color settings per job. An immutable snapshot can finish after navigation and keeps its original labels. Invalidate live capture on seek, swap, rendition, alignment, filter or geometry change. Ignore stale progress and results after cancellation. Complete a short EOF with explicit partial coverage when enough valid data remains. Never stretch a short clip to the requested duration.
- Retain reference-counted frames and release each after ingestion. Bound snapshot retention, queued bytes, scratch space and worker memory. Reject an oversized snapshot with actionable guidance. A 4K RGB48 pair is about 95 MiB, and retaining eight seconds at 30 fps would cost about 22.2 GiB. Keep the default 50-frame browsing buffer. A ten-second capture must stream.
- Use consumption credits and a small bounded queue. Proposed overload policy for timed capture on files is to slow media advancement while continuing to process SDL events and cancellation. Show when analysis limits playback. For an input that cannot be paced, terminate with incomplete coverage if data is lost. No silent skipping or unbounded queue growth. Send only required crops or scheduled frames where the selected metrics permit it.
- Carry rational cadence and actual media timestamps. Use the effective comparison rate after intentional frame-rate harmonization. Check continuity within timestamp precision. For variable or unverified rates, allow independently valid frame measurements and flag cadence-dependent metrics as unavailable. Avoid time-based QCS claims for irregular samples. Record the reason when synchronization or duration is insufficient.

**QCS and pooling**

Reuse PixVQA's `include/pixvqa/qcs.hpp` once per eligible metric and per NR side. Compute `100 × mean(clamp((score − lower) / (upper − lower), 0, 1))` on unrounded, equally spaced scores. Exclude NaN, count positive and negative infinity at their respective bounds, report exclusions and sample counts. Require at least two valid samples for interactive consistency reporting. Keep raw scores intact. QCS describes the score distribution across the sampled interval and does not encode the ordering of drops.

| Metric family | Default interval | Samples |
|---|---|---|
| PSNR, XPSNR, PU21-PSNR | 30–50 dB | Per-pair scores before sequence pooling |
| SSIM, MS-SSIM and PU21 variants | 0.8–1.0 | Per-pair similarities |
| VMAF | 70–100 | Finalized per-frame values after flushing |
| CVQA-HDR NR | 0–10 | Calibrated midpoint samples, separate per side |

Use CVQA's existing schedule of midpoint frames from complete intervals, with two complete intervals minimum. Report actual sample spacing and unused tail. Require expected counts, no synthetic samples and agreement with the model's pooling before emitting CVQA QCS.

For instance, 50 frames at 30 fps allow native QCS but only one complete default CVQA interval. Suggest Alt+M or an explicit shorter `cvqa-interval`. At this rate PixVQA rounds a requested 0.25 seconds to eight frames, giving six complete intervals in the buffer and an effective 3.75 samples per second. Report both requested and effective cadence. Never alter sampling silently.

**Exit check.** Match PixVQA's score traces and QCS on constant-rate fixtures, including thresholds, identical pairs, outliers, invalid samples and custom ranges. Test paused and looping buffers, 24/25/30/50/60 fps, fractional rates, VFR, unequal rates, time shifts, changed right input, seeks, dropped UI updates, EOF, a non-seekable pipe and a slow worker. Assert exact sample IDs and bounded retained memory.

### M5 — SimpleVQA, VMAF and XPSNR

**SimpleVQA.** Adapt PixVQA's `python/pixvqa_simplevqa/adapter.py` and persistent worker to consume streamed SDR pictures. Reuse prepared 448×448 spatial samples and rolling 32-frame SlowFast motion windows at the adapter's rounded-FPS cadence. Preserve its transforms, window overlap, final motion-window treatment and sequence regression. Avoid a second decode or re-encoding a temporary clip. Bound CPU memory as well as GPU memory. Require eight complete spatial samples per side, approximately eight seconds. An insufficient request should show available and required duration and suggest Alt+M.

Return one pooled score per requested SDR side. Reconcile PixVQA's CLI with its capability table and `docs/QCS.md`. Its current `qcs_eligible_selected` and `print_learned_qcs` branches allow a QCS line from one pooled SimpleVQA value. Remove that inconsistency, test mixed selections and document the CLI correction. Do not send a standalone QCS request to PixVQA for a SimpleVQA-only job.

**VMAF.** Treat PQ HDR VMAF as core release work. Factor `resolve_auto_vmaf_model` out of PixVQA's CLI for reuse by the worker. Use the existing CPU `VmafMeter`, pinned library and verified model assets. No Python or CUDA is required for VMAF.

| Effective input | Model family | Scoring geometry | Cadence |
|---|---|---|---|
| Valid SDR | SDR v1.0.16 | 1920×1080 at 3H or 3840×2160 at 1.5H | Standard at ≤30 fps, HFR above 30 |
| PQ or validated HLG → PQ | HDR v1.1.8 | Same two exact geometries | Same rational rate comparison |

- For HDR, generate actual limited-range 10-bit YUV 4:2:0 BT.2020 non-constant-luminance samples and pass `limited:bt2020:pq:bt2020nc` for both sides. A change of tags alone is invalid. Reject constant-luminance or conflicting inputs. Preserve the original HLG display transform for PU21.
- Check **scoring** dimensions, resolved constant rate and model availability. For a zoom crop that excludes VMAF, explain why and suggest `roi=full` if it restores supported geometry. Keep other results. No implicit scale, frame-rate assumption or SDR model substitution.
- Start a fresh context per job. Push in order, finish once, then match delayed scores to their original timestamps. M uses a fresh one-pair flush and carries a single-frame estimate label. Export the exact model ID, hash, rate, color specification and library version.

**XPSNR.** Keep one meter per contiguous fixed-rate sequence. Use PixVQA's integer-rate rule for temporal order, including the boundary at 32 fps. Reset history at each new job. Preserve the reference ordering and backend's pooled distortion calculation.

**Exit check.** Compare SimpleVQA on matched input tensors with the pinned file adapter. Verify below/at/above eight spatial samples. Compare HDR and SDR VMAF frame traces and pooling on identical reconstructed YUV against standalone PixVQA and its pinned libvmaf CLI. Verify the 30 fps boundary, unqualified crops and missing models. Compare XPSNR against the existing PixVQA/FFmpeg fixtures across both temporal orders.

### M6 — Reporting, controls and export

- Update [controls.cpp](../src/controls.cpp), CLI help, [README](../README.md) and [HDR status](HDR_STATUS.md). Keep Shift+M and Ctrl+Shift+M mode switching. Preserve Escape for quitting. Proposed cancellation gesture is pressing the active sequence shortcut again. Other requests while busy show the active job and cancellation hint.
- Show model loading, capture duration, processing progress, completion, cancellation and errors through the existing HUD. Keep the player interactive during warm-up and flush. Associate immediate built-in output and asynchronous PixVQA results with the same pair identity.
- Print the region, source and comparison times, dimensions, transfer and any derived rendering. Separate paired scores from left/right NR scores. For temporal output show the metric's native aggregate, valid count, minimum with timestamp, QCS and interval where meaningful. Identify sampled vs per-frame vs pooled results. Preserve PSNR pooling from mean MSE. Never invent a per-frame minimum for SimpleVQA.
- Proposed export control within `--metrics-options` is `export=off|csv|json|both`, default `off`. Use existing output naming conventions, unique job suffixes and no overwrite. Restrict writes to explicit user settings. Write versioned JSON with job metadata, effective options, coverage, provenance, sample records, summaries and errors. Emit equivalent CSV rows keyed by job, metric, side and timestamp. Use explicit status for unavailable or infinite values. Mark partial results and prevent interrupted writes from appearing complete.

**Exit check.** Exercise each example and shortcut, inspect a mixed success/failure report, parse both export formats and recompute QCS from the traces. Check that results arriving after playback has moved still identify the measured frames. No new top-level arguments or F4 window.

### M8 — Qualification and distribution

#### Platform commitments

Ship PixVQA separately. Qualify an installable CPU worker first, with optional model packs and acceleration. Keep platform/device detection and model verification in PixVQA. The following are **targets**, with support published only for combinations that pass on actual hardware.

| Environment | Initial qualification | Accelerator scope |
|---|---|---|
| Ubuntu x86-64 | Reference CPU build, native and learned metrics | NVIDIA CUDA for supported kernels and learned models |
| WSL2 | Test both applications in WSL2, including pipes and installed paths | NVIDIA CUDA where available. Treat native Windows to WSL bridging as separate work. |
| Windows x86-64 | Native CPU worker, learned installation, Unicode paths and process cleanup | NVIDIA CUDA plus a D3D11 HDR playback test |
| Apple Silicon macOS | Native arm64 CPU worker and learned installation without CUDA packages | Qualify PyTorch MPS for CVQA first, then SimpleVQA, plus a Metal HDR playback test |
| AMD or Intel machines without a qualified accelerator | CPU on supported operating systems | Intel Macs best effort. No promise of GPU inference. |

- Split the current Linux CUDA lockfile into shared and platform-specific dependency pins. Build and test separate CPU-only, CUDA and macOS installations. Keep checkpoints and model revisions pinned and verified. Provision assets during explicit setup. Validate offline startup, missing assets and redistribution notices before publishing packages.
- Resolve `device=auto` to a qualified backend per metric and report fallback. `cpu` forces CPU. `gpu` requests an available qualified accelerator for accelerator-capable metrics, while `cuda` and `mps` require that specific backend. If the requested backend is unsupported for such a metric, report it as unavailable. CPU-only VMAF and QCS remain on CPU and identify themselves. A GPU request must never silently turn into CPU learned inference.
- Verify repeatability and cross-device agreement using fixed inputs, checkpoint versions and FP32. Test memory pressure with the player, scopes and model loaded together, especially on unified memory. Measure operator support in both models before advertising MPS. Allow CPU inference independently when an accelerator fails qualification.

Use these provisional hardware tiers for testing. Include a CPU-only host with 16 GB of RAM, NVIDIA cards with 8 GB and 12–16 GB of VRAM, and Apple Silicon with 16 GB and 24–32 GB of unified memory. Test simultaneous models on larger machines where available. Base published hardware recommendations on measured peak memory and sustained throughput.

#### Ten-second acceptance scenario

Use two aligned 1920×1080 clips at exactly 30 fps with a known quality drop in the test clip. Use full picture, default sampling and the same comparison interval for each run. Enable the learned models. This scenario uses the actual submitted pictures as the numerical reference.

1. Start `--metrics auto,nr` with SDR inputs. Press Alt+M on frame zero. Expect 300 pairs, indices 0–299, and 300 full-reference samples per selected eligible metric. Each side gets ten CVQA samples at indices 15, 45, …, 285, its own sampled QCS and one pooled SimpleVQA result. There is no SimpleVQA QCS.
2. Repeat on the same fixtures with a test-only buffer capacity of 300 pairs and enough memory. Press Ctrl+M after it fills. The ordered keys, counts, worst timestamps, aggregates and QCS should agree within the registered tolerances. Running a ping-pong loop must not double the sample count.
3. Use the default 50-frame buffer at the same rate. Expect native scores and QCS, a short-window diagnostic for each ineligible learned sequence, and a working single-pair CVQA estimate on M.
4. Repeat the timed test with `--hdr` and two PQ inputs. Expect the PU21 family, standard-rate HDR VMAF and per-side CVQA. Exclude SimpleVQA. Substitute HLG on one side and verify the conversion label and selected peak for each qualified PQ-only model. Repeat with different preview exposures and confirm identical scores.
5. Remove the learned environment and repeat the PQ run. Native metrics and QCS still complete. Restore it, interrupt a capture, then restart. Verify that no sample, score or model history leaks into the next job.

#### Release validation

| Test layer | Evidence required |
|---|---|
| Player regression | Extend `tests/tests.mk`, `tests/check_input_options.sh` and `tests/integration_video_compare.cpp`. Run `make check`, `make integration` and `make stress` without PixVQA. Cover no-worker startup and unchanged M behavior. |
| Cross-repository contract | Add a dedicated `make check-pixvqa-ipc PIXVQA_BIN=/absolute/path/to/pixvqa` lane against a pinned PixVQA build. Exercise the protocol fixtures, a real installed worker, an incompatible worker, model failures, cancel/restart and orderly exit. |
| Native numeric parity | Extend PixVQA's frame IPC tests and reuse `scripts/test_vmaf_hdr.py`, `test_vmaf_hdr_auto_params.py`, `test_xpsnr_ffmpeg.py` and `test_qcs.py`. Compare identical bytes or identical display-light values. Independently quantify RGB round-trip differences from original decoded YUV. |
| Learned metrics | Extend `tests/test_frame_ipc_cvqa.py`, `scripts/test_simplevqa_reference.py`, worker and learned CLI tests. Run mock coverage in ordinary CI. Use genuine pinned checkpoints on platform runners for score, ranking, pooling and memory tests. |
| Release packaging | Fresh install from unrelated working directory, path with spaces, CPU-only system, offline model reuse, missing model, old protocol, multiple renditions, paused playback and HDR output switching. Publish a tested player/worker version matrix and limitations. |

Use deterministic synthetic patches and short, rights-cleared moving clips across SDR, PQ, HLG and mixed inputs. Save input identities, expected sample schedules, hardware, software versions, score traces and peak memory with the test results. Freeze tolerances against reference runs before accepting a new path. For example, PixVQA's HDR VMAF test uses an absolute tolerance of `1e-4` on identical inputs. A hardware test that was skipped remains unverified.

#### Performance targets

The experimental RTX 5080 run measured about 18.5 s of model loading, 1.06 s for a warm 1080p CVQA pair and 4.15 s for a warm 4K pair, of which about 16 ms was preprocessing and inference. These are single-run SDR worker observations. Re-measure the complete path after removing per-byte Python hashing.

| Measurement | Proposed acceptance target |
|---|---|
| Built-in only | No additional worker, thread, frame retention or model loading |
| SDL thread, single-pair submission | Under 1 ms at p95, frame references only |
| Warm 4K CVQA pair on RTX 5080 | Under 250 ms at p95 including transfer and processing |
| Warm 4K native HDR pair | Under 1 s at p95 for the PU21 group on a recorded reference machine. Report VMAF separately. |
| Sustained sequence and cancellation | No unbounded growth or silent drops, bounded shutdown under a hung worker, no orphan processes |

Collect cold and warm timings separately over repeated runs. Break down model startup, packing, transfer, color conversion, inference, flush and presentation. Measure sustained processed fps versus media fps, player frame times and peak host/device memory at 1080p and 2160p. A 4K RGB48 pair at 30 fps needs about 3 GB/s of raw transfer before overhead. Benchmark this in M1 so performance work can start early. Record real-time limits instead of inferring them from per-frame latency.

## Delivery and approval

1. **Connect one SDR metric.** Agree on FIPC/3 fixtures and compatibility policy in PixVQA. Pair that change with the smallest video-compare client that runs a single real SDR metric. Exercise packaging on each intended OS immediately.
2. **Prove the two key results early.** Review an HDR PU21 comparison and an independently scored CVQA pair from the same paused scene. Qualify HLG rendering independently from native PQ. Run an early HDR VMAF conversion comparison before committing to the M5 implementation.
3. **Prove the timeline.** Compare a Ctrl+M snapshot with an Alt+M capture over the same timeline and frozen settings. Check sample identity, aggregates and QCS before integrating SimpleVQA and the temporal meters.
4. **Release in dependency order.** Tag and package the compatible PixVQA worker, then qualify the SDL3 HDR player against that artifact. Publish the exact combinations that passed. Disable failing optional backend capabilities independently. Keep the built-in path available as the rollback.

**Review choices before implementation**

| Decision | Proposed default | Reason |
|---|---|---|
| Cancellation | Press the active sequence shortcut again | Keep Escape and existing display controls unchanged. |
| Export | `export=off` inside `--metrics-options` | Allow CSV and JSON without adding another argument or writing files by default. |
| Timed capture overload | Slow file advancement and keep UI controls responsive | Preserve temporal inputs instead of losing samples. |
| Interactive QCS | Require at least two valid, regularly spaced samples | A single value cannot describe variation across the interval. |
| Built-in SDR VMAF ordering | Preserve current ordering and show direction | Correct any historical behavior in an independently reviewed change. |

Native PQ HDR VMAF is a release requirement. Converted HLG model support and MPS acceleration each require their own qualification evidence.
