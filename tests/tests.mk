# Included by the root makefile; paths are relative to the repository root.

test_src = $(wildcard tests/test_*.cpp)
test_obj = $(test_src:.cpp=.o)
test_dep = $(test_obj:.o=.d)
test_bin = $(patsubst %.cpp,%$(EXE),$(test_src))

integration_src = tests/integration_video_compare.cpp
integration_obj = $(integration_src:.cpp=.o)
integration_dep = $(integration_obj:.o=.d)
integration_bin = tests/integration_video_compare$(EXE)
integration_app_obj = $(filter-out src/main.o,$(obj))
INTEGRATION_PARALLEL ?= 1
integration_timeout_s ?= 45
stress_timeout_s ?= 35
# Override with STRESS_RUNS=100 make stress
stress_runs ?= $(if $(STRESS_RUNS),$(STRESS_RUNS),20)

test_artifacts = $(test_obj) $(test_dep) $(test_bin) $(integration_obj) $(integration_dep) $(integration_bin) \
	tests/benchmark_pixvqa_ipc.o tests/benchmark_pixvqa_ipc.d tests/benchmark_pixvqa_ipc$(EXE)

-include $(test_dep) $(integration_dep) tests/benchmark_pixvqa_ipc.d

test: $(target)
	./$(target) -w 800x docs/images/screenshot_1.jpg docs/images/screenshot_2.jpg

# Keep test objects as explicit prerequisites even before their first .d files exist.
$(test_bin): tests/test_%$(EXE): tests/test_%.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(TEST_LIBS)

# Link the production DurationDeriver, not a test-local implementation.
tests/test_duration_deriver$(EXE): src/duration_deriver.o
tests/test_controls$(EXE): src/controls.o

tests/test_frame_metadata$(EXE): TEST_LIBS = $(LDLIBS)
tests/test_progress_dots$(EXE): TEST_LIBS = $(LDLIBS)
tests/test_split_texture_upload_cache$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_sdr_texture_render$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_queue$(EXE): TEST_LIBS = -pthread
tests/test_row_workers$(EXE): TEST_LIBS = -pthread

tests/test_playback_timing$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_playback_seek$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_playback_navigation$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_playback_keyframe$(EXE): src/keyframe_index_probe.o
tests/test_playback_keyframe$(EXE): TEST_LIBS = $(LDLIBS)

decoder_test_objects = src/demuxer.o src/keyframe_index_probe.o src/keyframe_navigation.o \
	src/ffmpeg.o src/side_aware_logger.o src/core_types.o src/string_utils.o src/video_decoder.o src/duration_deriver.o
tests/test_timestamps$(EXE): $(decoder_test_objects)
tests/test_timestamps$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_metrics_options$(EXE): src/metrics_options.o $(decoder_test_objects)
tests/test_metrics_options$(EXE): TEST_LIBS = $(LDLIBS)
pixvqa_test_objects = src/metrics_export.o src/metrics_file.o src/version.o src/pixvqa_client.o src/pixvqa_reply.o src/pixvqa_process.o src/pixvqa_picture.o src/hdr_color.o src/metrics_options.o src/frame_metadata.o $(decoder_test_objects)
tests/test_metrics_output$(EXE): src/metrics_output.o $(pixvqa_test_objects)
tests/test_metrics_output$(EXE): TEST_LIBS = $(LDLIBS)
tests/test_pixvqa_client$(EXE): src/metrics_output.o $(pixvqa_test_objects)
tests/test_pixvqa_client$(EXE): TEST_LIBS = $(LDLIBS)

tests/benchmark_pixvqa_ipc$(EXE): tests/benchmark_pixvqa_ipc.o $(pixvqa_test_objects)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: bench-pixvqa-ipc
bench-pixvqa-ipc: tests/benchmark_pixvqa_ipc$(EXE)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to the PixVQA executable"; exit 1; }
	./tests/benchmark_pixvqa_ipc$(EXE) "$(PIXVQA_BIN)"

# Checking the vendored protocol is optional when only a worker binary is available.
.PHONY: check-pixvqa-contract
check-pixvqa-contract:
	python3 tests/check_pixvqa_contract.py "$(PIXVQA_SOURCE)"

# Advertise new metrics to the same executable used by the client tests.
.PHONY: check-pixvqa-extension
check-pixvqa-extension: tests/test_pixvqa_client$(EXE)
	python3 tests/check_pixvqa_extension.py $<

ifneq ($(strip $(PIXVQA_SOURCE)),)
check-pixvqa-ipc: check-pixvqa-contract
endif

.PHONY: check-pixvqa-ipc
check-pixvqa-ipc: tests/test_pixvqa_client$(EXE)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to the PixVQA executable"; exit 1; }
	./tests/test_pixvqa_client$(EXE) "$(PIXVQA_BIN)"

.PHONY: bench-pixvqa-cvqa
bench-pixvqa-cvqa: tests/benchmark_pixvqa_ipc$(EXE)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to a PixVQA executable with CVQA configured"; exit 1; }
	./tests/benchmark_pixvqa_ipc$(EXE) "$(PIXVQA_BIN)" --nr

.PHONY: bench-pixvqa-vmaf
bench-pixvqa-vmaf: tests/benchmark_pixvqa_ipc$(EXE)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to a PixVQA executable with pinned libvmaf"; exit 1; }
	./tests/benchmark_pixvqa_ipc$(EXE) "$(PIXVQA_BIN)" --vmaf

.PHONY: check-pixvqa-cvqa
check-pixvqa-cvqa: $(integration_bin) tests/test_hdr_preview_display$(EXE)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to a PixVQA executable with CVQA configured"; exit 1; }
	./tests/test_hdr_preview_display$(EXE) "$(PIXVQA_BIN)" --nr
	@set -e; media=$$(mktemp -d); trap 'rm -rf "$$media"' EXIT; \
	tests/generate_integration_media.sh "$$media" --metrics; \
	PIXVQA_TEST_CVQA=1 PIXVQA_BIN="$(PIXVQA_BIN)" ./$(integration_bin) hdr-frame-metrics "$$media/metrics_hlg.mkv" "$$media/metrics_pq.mkv"; \
	PIXVQA_TEST_CVQA=1 PIXVQA_BIN="$(PIXVQA_BIN)" ./$(integration_bin) hdr-sequence-metrics "$$media/metrics_sequence_hlg.mkv" "$$media/metrics_sequence_pq.mkv"

.PHONY: check-pixvqa-vmaf check-pixvqa-vmaf-uhd
check-pixvqa-vmaf-uhd: export PIXVQA_TEST_VMAF_UHD=1
check-pixvqa-vmaf check-pixvqa-vmaf-uhd: $(integration_bin)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to a PixVQA executable with pinned libvmaf"; exit 1; }
	@set -e; media=$$(mktemp -d); trap 'rm -rf "$$media"' EXIT; \
	tests/generate_integration_media.sh "$$media" --vmaf; \
	for pair in hlg-hlg pq-pq hlg-pq; do \
	  PIXVQA_BIN="$(PIXVQA_BIN)" ./$(integration_bin) hdr-vmaf \
	    "$$media/metrics_ref_$${pair%-*}.mkv" "$$media/metrics_test_$${pair#*-}.mkv"; \
	done

.PHONY: check-metrics-exports check-pixvqa-exports check-pixvqa-exports-uhd
check-metrics-exports: tests/test_pixvqa_client$(EXE)
	python3 tests/check_metrics_exports.py --client $<

check-pixvqa-exports-uhd: export PIXVQA_TEST_VMAF_UHD=1
check-pixvqa-exports check-pixvqa-exports-uhd: $(integration_bin)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to PixVQA with pinned libvmaf and CVQA configured"; exit 1; }
	PIXVQA_BIN="$(PIXVQA_BIN)" python3 tests/check_metrics_exports.py --playback $<

PIXVQA_TEST_PYTHON ?= python3
.PHONY: qualify-pixvqa
qualify-pixvqa: $(integration_bin) check-pixvqa-ipc
	PIXVQA_BIN="$(PIXVQA_BIN)" "$(PIXVQA_TEST_PYTHON)" tests/qualify_pixvqa.py $< $(PIXVQA_TEST_ARGS)

.PHONY: check-pixvqa-cambi
check-pixvqa-cambi: $(integration_bin)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to PixVQA with libvmaf"; exit 1; }
	PIXVQA_BIN="$(PIXVQA_BIN)" "$(PIXVQA_TEST_PYTHON)" tests/check_cambi.py $<

.PHONY: check-pixvqa-perceptual
check-pixvqa-perceptual: $(integration_bin)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to PixVQA with ColorVideoVDP configured"; exit 1; }
	PIXVQA_BIN="$(PIXVQA_BIN)" "$(PIXVQA_TEST_PYTHON)" tests/check_perceptual.py $< $(PIXVQA_TEST_ARGS)

.PHONY: check-pixvqa-simplevqa
check-pixvqa-simplevqa: $(integration_bin)
	@test -n "$(PIXVQA_BIN)" || { echo "Set PIXVQA_BIN to PixVQA with libvmaf, CVQA and SimpleVQA"; exit 1; }
	PIXVQA_BIN="$(PIXVQA_BIN)" python3 tests/check_metrics_exports.py --simplevqa $<

.PHONY: check-pixvqa-playback
check-pixvqa-playback: check-pixvqa-ipc $(integration_bin) tests/test_hdr_preview_display$(EXE)
	./tests/test_hdr_preview_display$(EXE) "$(PIXVQA_BIN)"
	@set -e; media=$$(mktemp -d); trap 'rm -rf "$$media"' EXIT; \
	tests/generate_integration_media.sh "$$media" --metrics; \
	PIXVQA_BIN="$(PIXVQA_BIN)" ./$(integration_bin) frame-metrics "$$media/stress_left_25.mp4" "$$media/stress_right_25.mp4"; \
	PIXVQA_BIN="$(PIXVQA_BIN)" ./$(integration_bin) hdr-frame-metrics "$$media/metrics_hlg.mkv" "$$media/metrics_pq.mkv"; \
	PIXVQA_BIN="$(PIXVQA_BIN)" ./$(integration_bin) hdr-sequence-metrics "$$media/metrics_sequence_hlg.mkv" "$$media/metrics_sequence_pq.mkv"

tests/test_demuxer_keyframe_seekable$(EXE): $(decoder_test_objects)
tests/test_demuxer_keyframe_seekable$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_seek_decoder$(EXE): $(decoder_test_objects)
tests/test_seek_decoder$(EXE): TEST_LIBS = $(LDLIBS)


format_converter_objects = src/format_converter.o src/frame_metadata.o src/ffmpeg.o src/side_aware_logger.o src/core_types.o src/hdr_color.o
tests/test_format_converter$(EXE): $(format_converter_objects)
tests/test_format_converter$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_video_frame_buffer_pool$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_font_selection$(EXE): src/font_selection.o
tests/test_font_selection$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hud_text_cache$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_native_display_warning$(EXE): src/hdr_output.o
tests/test_hdr_native_display_warning$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_video_filterer$(EXE): $(decoder_test_objects) src/video_filterer.o src/video_filter_context.o src/frame_metadata.o src/tone_mapping.o src/hdr_metadata.o
tests/test_video_filterer$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_tone_mapping$(EXE): src/tone_mapping.o
tests/test_tone_mapping$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_color$(EXE): src/hdr_color.o
tests/test_hlg_pq$(EXE): src/hdr_color.o
tests/test_hlg_pq$(EXE): TEST_LIBS = $(LDLIBS)
tests/test_hdr_color$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_pixel_readout$(EXE): src/hdr_color.o
tests/test_hdr_pixel_readout$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_display_readout$(EXE): src/display_readout.o src/hdr_color.o $(decoder_test_objects)
tests/test_display_readout$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_png$(EXE): src/png_saver.o $(format_converter_objects)
tests/test_hdr_png$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_difference$(EXE): src/hdr_difference.o src/hdr_color.o
tests/test_hdr_difference$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_difference_scale_cache$(EXE): src/hdr_difference.o src/hdr_color.o
tests/test_hdr_difference_scale_cache$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_native_upload_staging$(EXE) tests/test_hdr_playback$(EXE): src/hdr_difference.o src/hdr_color.o src/hdr_native_fp16_upload.o
tests/test_hdr_native_upload_staging$(EXE) tests/test_hdr_playback$(EXE): TEST_LIBS = $(LDLIBS)
tests/test_hdr_playback$(EXE): src/hdr_preview.o

tests/test_hdr_preview$(EXE): src/hdr_preview.o src/hdr_color.o src/hdr_difference.o
tests/test_hdr_preview$(EXE): TEST_LIBS = $(LDLIBS) -pthread

tests/test_hdr_preview_display$(EXE): $(integration_app_obj)
tests/test_hdr_preview_display$(EXE): TEST_LIBS = $(LDLIBS) -pthread

tests/test_hdr_luminance_metrics$(EXE): src/hdr_luminance_metrics.o src/hdr_color.o src/hdr_metadata.o src/core_types.o
tests/test_hdr_luminance_metrics$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_luminance_waveform$(EXE): src/hdr_luminance_waveform.o src/hdr_luminance_waveform_slice.o src/hdr_luminance_scope_row.o src/hdr_color.o src/hdr_metadata.o src/core_types.o
tests/test_hdr_luminance_waveform$(EXE): TEST_LIBS = $(LDLIBS)

hdr_scope_objects = src/hdr_luminance_histogram.o src/hdr_vectorscope.o src/hdr_vectorscope_projection.o src/hdr_luminance_scope_row.o src/hdr_luminance_waveform.o \
	src/hdr_luminance_waveform_slice.o src/hdr_color.o src/hdr_metadata.o src/core_types.o src/hdr_scope_job.o src/hdr_scope_waveform_result.o src/hdr_scope_channels.o

tests/test_hdr_luminance_histogram$(EXE) tests/test_hdr_vectorscope$(EXE): $(hdr_scope_objects) src/hdr_native_fp16_upload.o src/hdr_difference.o
tests/test_hdr_scope_channels$(EXE): $(hdr_scope_objects) src/hdr_scope_options.o
tests/test_hdr_luminance_histogram$(EXE) tests/test_hdr_vectorscope$(EXE) tests/test_hdr_scope_channels$(EXE): TEST_LIBS = $(LDLIBS) -pthread

tests/test_hdr_scope_options$(EXE): src/hdr_scope_options.o

tests/test_hdr_scope_job$(EXE): src/hdr_scope_job.o src/core_types.o
tests/test_hdr_scope_job$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_native_scope_mailbox$(EXE): src/hdr_scope_job.o src/core_types.o
tests/test_hdr_native_scope_mailbox$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_native_scope_acceptance$(EXE): src/hdr_native_scope_acceptance.o src/hdr_scope_job.o src/core_types.o
tests/test_hdr_native_scope_acceptance$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_scope_async_stress$(EXE): src/hdr_scope_job.o src/core_types.o
tests/test_hdr_scope_async_stress$(EXE): TEST_LIBS = $(LDLIBS) -pthread

tests/test_hdr_scope_resize$(EXE): src/hdr_scope_presentation.o src/hdr_scope_options.o src/scope_window.o src/scope_color.o src/sdl_event_info.o src/hdr_waveform_presentation.o src/hdr_histogram_presentation.o src/hdr_vectorscope_presentation.o src/font_selection.o \
	$(hdr_scope_objects)
tests/test_hdr_scope_resize$(EXE): TEST_LIBS = $(LDLIBS)

# Exercise presentation and the real VideoCompare scope scheduler without opening the main HDR display.
tests/test_hdr_scope_manager_lifecycle$(EXE): $(integration_app_obj)
tests/test_hdr_scope_manager_lifecycle$(EXE): TEST_LIBS = $(LDLIBS) -pthread

tests/test_hdr_metadata$(EXE): tests/test_hdr_metadata.o src/hdr_metadata.o src/core_types.o
tests/test_hdr_metadata$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_hdr_yuv_fixture$(EXE): tests/test_hdr_yuv_fixture.o $(format_converter_objects) src/hdr_metadata.o \
	src/hdr_vectorscope.o src/hdr_vectorscope_projection.o src/hdr_luminance_scope_row.o src/hdr_luminance_waveform.o src/hdr_luminance_waveform_slice.o
tests/test_hdr_yuv_fixture$(EXE): TEST_LIBS = $(LDLIBS) -pthread

tests/test_hdr_sdl_audit$(EXE): TEST_LIBS = $(LDLIBS)

tests/test_scope_color$(EXE): src/scope_color.o
tests/test_scope_color$(EXE): TEST_LIBS = $(LDLIBS)

ifeq ($(shell uname),Linux)
$(integration_obj): override CXXFLAGS += -DTEST_WRAP_SEEK
integration_wrap_seek = -Wl,--wrap=av_seek_frame -Wl,--wrap=TTF_RenderText_Blended \
	-Wl,--wrap=TTF_RenderText_Blended_Wrapped -Wl,--wrap=SDL_PollEvent -Wl,--wrap=SDL_RenderPresent
endif

$(integration_bin): $(integration_obj) $(integration_app_obj)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(integration_wrap_seek) $(LDLIBS)

test_runs = $(patsubst tests/test_%.cpp,run-test-%,$(test_src))
CHECK_JOBS ?= 4

# Keep each test's diagnostics together on Make versions that support it.
ifneq ($(filter check check-unit,$(MAKECMDGOALS)),)
  MAKEFLAGS += $(if $(filter output-sync,$(.FEATURES)),--output-sync=target)
endif

.PHONY: check check-unit $(test_runs)
# Older Make versions only expose -j when expanding recipes. Inherit the
# jobserver when present and keep multi-goal builds in one dependency graph.
ifeq ($(MAKECMDGOALS),check)
check:
	@$(MAKE) $(if $(filter -j%,$(MFLAGS)),,-j$(CHECK_JOBS)) check-unit
else
check: check-unit
endif

# Give the longest tests a head start. Make runs each prerequisite once.
check-unit: run-test-pixvqa_client run-test-hdr_native_upload_staging \
	check-input-options check-metrics-exports check-pixvqa-preview check-pixvqa-discovery \
	$(test_runs) check-textures

$(test_runs): run-test-%: tests/test_%$(EXE)
	@echo "Running $<"
	@./$<

.PHONY: check-input-options check-pixvqa-preview check-pixvqa-discovery check-textures
check-input-options: $(target)
	sh tests/check_input_options.sh ./$(target)

check-pixvqa-preview: run-test-hdr_preview_display tests/test_pixvqa_client$(EXE)
	PIXVQA_TEST_SCENARIO=preview ./tests/test_hdr_preview_display$(EXE) ./tests/test_pixvqa_client$(EXE)

check-pixvqa-discovery: tests/test_pixvqa_client$(EXE)
	@set -e; temp=$$(mktemp -d); trap 'rm -rf "$$temp"' EXIT; \
	mkdir -p "$$temp/worker bin"; \
	cp ./tests/test_pixvqa_client$(EXE) "$$temp/worker bin/pixvqa$(EXE)"; \
	PATH="$$temp/worker bin:$$PATH" ./tests/test_pixvqa_client$(EXE) --discover 2>"$$temp/stderr" || { cat "$$temp/stderr"; exit 1; }; \
	if grep -q 'Test worker quiet' "$$temp/stderr" || ! grep -q 'Test worker verbose' "$$temp/stderr"; then \
		echo "Unexpected PixVQA diagnostics"; cat "$$temp/stderr"; exit 1; \
	fi

# SDL 3.4.2 can fall back to software when Xvfb has no matching GLX visual.
check-textures: run-test-sdr_texture_render run-test-split_texture_upload_cache
	./tests/test_split_texture_upload_cache$(EXE) --10-bpc
	@set -e; if command -v xvfb-run >/dev/null 2>&1; then \
		export SDL_VIDEO_FORCE_EGL=1 SDL_RENDER_DRIVER=opengl; \
		echo "Running tests/test_sdr_texture_render under Xvfb (OpenGL)"; \
		xvfb-run -a -s '-screen 0 1280x720x24' ./tests/test_sdr_texture_render --accelerated; \
		echo "Running tests/test_split_texture_upload_cache --10-bpc --accelerated"; \
		xvfb-run -a -s '-screen 0 1280x720x24' ./tests/test_split_texture_upload_cache --10-bpc --accelerated; \
	else \
		echo "SKIP accelerated SDR/10-bpc pixel tests (xvfb-run not available)"; \
	fi

.PHONY: integration
integration: $(integration_bin) tests/test_pixvqa_client$(EXE) tests/test_playback_keyframe$(EXE) tests/test_seek_decoder$(EXE) tests/test_demuxer_keyframe_seekable$(EXE) tests/test_video_filterer$(EXE)
	@set -e; \
	if command -v timeout >/dev/null 2>&1 && timeout --version >/dev/null 2>&1; then \
		wrap="timeout $(integration_timeout_s)s"; \
	else \
		wrap=""; \
	fi; \
	media=$$(mktemp -d); \
	trap 'rm -rf "$$media"' EXIT; \
	echo "Generating integration fixtures in $$media"; \
	tests/generate_integration_media.sh "$$media"; \
	$(run_integration)

# Keep the real-time sync checks together. All three groups read the same fixtures.
ifeq ($(INTEGRATION_PARALLEL),1)
# Background shells ignore Ctrl+C. Track their PIDs in "$@" and let each
# finish its current test before the parent removes the shared fixtures.
run_integration = \
	echo "Running integration groups in parallel (seek and display, sync, playback and navigation)"; \
	set --; \
	trap 'trap "" HUP INT TERM; kill "$$@" 2>/dev/null || :; wait; exit 1' HUP INT TERM; \
	( trap 'exit 1' TERM; $(integration_seek); $(integration_display) ) >"$$media/seek.log" 2>&1 & set -- "$$@" $$!; \
	( trap 'exit 1' TERM; $(integration_sync) ) >"$$media/sync.log" 2>&1 & set -- "$$@" $$!; \
	( trap 'exit 1' TERM; $(integration_playback); $(integration_navigation) ) >"$$media/playback.log" 2>&1 & set -- "$$@" $$!; \
	status=0; \
	while [ -n "$$1" ]; do \
		wait "$$1" || status=$$?; \
		shift; \
	done; \
	trap - HUP INT TERM; \
	cat "$$media/seek.log" "$$media/sync.log" "$$media/playback.log"; \
	exit "$$status"
else
run_integration = \
	$(integration_seek); \
	$(integration_playback); \
	$(integration_sync); \
	$(integration_navigation); \
	$(integration_display)
endif

integration_seek = \
	echo "Running fractional frame rate synchronization"; \
	$$wrap ./tests/test_video_filterer$(EXE) "$$media/left_25.mp4" "$$media/right_ntsc.mp4"; \
	$$wrap ./tests/test_video_filterer$(EXE) "$$media/left_offset_25.mp4" "$$media/right_ntsc.mp4" 20000; \
	echo "Running seek decoder regressions (MPEG-TS, MP4, Matroska)"; \
	$$wrap ./tests/test_seek_decoder$(EXE) --still docs/images/screenshot_1.jpg; \
	$$wrap ./tests/test_seek_decoder$(EXE) "$$media/seek_marked.ts" "$$media/seek_marked.mp4" "$$media/seek_marked.mkv"; \
	for container in ts mp4 mkv; do \
		echo "Running independently encoded seek synchronization ($$container)"; \
		$$wrap ./$(integration_bin) seek-sync "$$media/seek_marked.$$container" "$$media/seek_marked_alt.$$container"; \
	done; \
	if [ -f "$$media/seek_hevc_marked.mkv" ] && [ -f "$$media/seek_hevc_marked_alt.mkv" ]; then \
		echo "Running independently encoded seek synchronization (10-bit HEVC Matroska)"; \
		$$wrap ./$(integration_bin) seek-sync "$$media/seek_hevc_marked.mkv" "$$media/seek_hevc_marked_alt.mkv"; \
	else \
		echo "SKIP 10-bit HEVC seek synchronization (libx265 10-bit encoder unavailable)"; \
	fi; \
	echo "Running pipe-seek with a non-seekable left, right and inactive right input"; \
	$$wrap ./$(integration_bin) pipe-seek pipe:0 "$$media/seek_marked_alt.ts" < "$$media/seek_marked.ts"; \
	$$wrap ./$(integration_bin) pipe-seek "$$media/seek_marked_alt.ts" pipe:0 < "$$media/seek_marked.ts"; \
	$$wrap ./$(integration_bin) pipe-seek "$$media/seek_marked_alt.ts" "$$media/seek_marked.ts" pipe:0 < "$$media/seek_marked.ts"; \
	echo "Running tests/test_playback_keyframe with indexed GOP fixture"; \
	./tests/test_playback_keyframe "$$media/seek_right_gop25.mp4"; \
	echo "Running tests/test_demuxer_keyframe_seekable (pipe nonseekable gate)"; \
	./tests/test_demuxer_keyframe_seekable "$$media/seek_right_gop25.mp4" "$$media/kf_ffv1_default.mkv" "$$media/kf_ffv1_gop1.mkv"

integration_playback = \
	echo "Running $(integration_bin) baseline"; \
	$$wrap ./$(integration_bin) baseline "$$media/left_25.mp4" "$$media/right0_25.mp4"; \
	(unset PIXVQA_BIN; $$wrap ./$(integration_bin) frame-metrics "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"); \
	PIXVQA_TEST_SCENARIO=playback PIXVQA_BIN=./tests/test_pixvqa_client$(EXE) $$wrap ./$(integration_bin) frame-metrics "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
	echo "Running $(integration_bin) event-injection"; \
	$$wrap ./$(integration_bin) event-injection "$$media/left_25.mp4" "$$media/right0_25.mp4" "$$media/right1_25.mp4"; \
	echo "Running $(integration_bin) high-dpi-input"; \
	$$wrap ./$(integration_bin) high-dpi-input "$$media/left_25.mp4" "$$media/right0_25.mp4"; \
	echo "Running $(integration_bin) seek"; \
	$$wrap ./$(integration_bin) seek "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
	echo "Running $(integration_bin) still-seek"; \
	$$wrap ./$(integration_bin) still-seek docs/images/screenshot_1.jpg docs/images/screenshot_2.jpg; \
	echo "Running $(integration_bin) startup-still-seek"; \
	$$wrap ./$(integration_bin) startup-still-seek docs/images/screenshot_1.jpg docs/images/screenshot_2.jpg; \
	echo "Running $(integration_bin) sync-mismatch"; \
	$$wrap ./$(integration_bin) sync-mismatch "$$media/sync_left_25.mp4" "$$media/sync_right_30.mp4"; \
	$$wrap ./$(integration_bin) sync-mismatch "$$media/multi_sync_24.mp4" "$$media/multi_sync_ntsc.mkv"; \
	$$wrap ./$(integration_bin) seek-auto-fps "$$media/multi_sync_24.mp4" "$$media/multi_sync_60.mp4"; \
	$$wrap ./$(integration_bin) seek-auto-fps "$$media/multi_sync_24.mkv" "$$media/multi_sync_60.mkv"; \
	KEYFRAME_NAV_SHIFT_MS=-200 $$wrap ./$(integration_bin) seek-shift "$$media/sync_left_25.mp4" "$$media/sync_right_30.mp4"; \
	$$wrap ./$(integration_bin) seek-shift "$$media/sync_left_25.mp4" "$$media/sync_right_30.mp4" "$$media/sync_right_30.mp4"; \
	KEYFRAME_NAV_SHIFT_MS=-100 $$wrap ./$(integration_bin) seek-auto-fps "$$media/multi_sync_60.mp4" "$$media/multi_sync_24.mp4"; \
	KEYFRAME_NAV_SHIFT_MS=500 $$wrap ./$(integration_bin) seek-precision "$$media/multi_sync_24.mp4" "$$media/multi_sync_24.mkv"; \
	$$wrap ./$(integration_bin) seek-precision "$$media/multi_sync_24.mp4" "$$media/multi_sync_24.mkv"; \
	$$wrap ./$(integration_bin) seek-precision "$$media/multi_sync_24.mkv" "$$media/multi_sync_24.mp4"

integration_sync = \
	echo "Running $(integration_bin) multi-right-sync"; \
	$$wrap ./$(integration_bin) multi-right-sync "$$media/multi_sync_left_30.mp4" "$$media/multi_sync_right0_25.mp4" "$$media/multi_sync_right1_25.mp4"; \
	echo "Running $(integration_bin) multi-right-sync with three different rates"; \
	$$wrap ./$(integration_bin) multi-right-sync "$$media/multi_sync_60.mp4" "$$media/multi_sync_left_30.mp4" "$$media/multi_sync_right0_25.mp4"; \
	for shift in -10 0 10; do \
		KEYFRAME_NAV_SHIFT_MS=$$shift $$wrap ./$(integration_bin) multi-right-sync "$$media/seek_left_25.mp4" "$$media/multi_sync_30.mkv" "$$media/multi_sync_right0_25.mp4"; \
	done; \
	KEYFRAME_NAV_SHIFT_MS=-17 $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_left_30.mp4" "$$media/multi_sync_30.mkv" "$$media/multi_sync_left_30.mp4"; \
	HALF_RATE_RIGHTS=1 $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_left_30.mp4" "$$media/multi_sync_60.mkv" "$$media/multi_sync_60.mp4"; \
	KEYFRAME_NAV_SHIFT_MS=21 $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_24.mp4" "$$media/multi_sync_24.mkv" "$$media/multi_sync_24.mp4"; \
	KEYFRAME_NAV_SHIFT_MS=63 $$wrap ./$(integration_bin) quantized-sync "$$media/catchup_24.mp4" "$$media/catchup_24.mkv" "$$media/catchup_24.mp4"; \
	KEYFRAME_NAV_SHIFT_MS=84 $$wrap ./$(integration_bin) quantized-sync "$$media/catchup_30.mp4" "$$media/catchup_30.mkv" "$$media/catchup_30.mp4"; \
	KEYFRAME_NAV_SHIFT_MS=21 $$wrap ./$(integration_bin) quantized-sync "$$media/catchup_120.mp4" "$$media/catchup_120.mkv" "$$media/catchup_120.mp4"; \
	KEYFRAME_NAV_SHIFT_MS=21 $$wrap ./$(integration_bin) quantized-sync "$$media/catchup_120.mp4" "$$media/catchup_120.mp4" "$$media/catchup_120.mkv"; \
	for shift in -21 21; do \
		KEYFRAME_NAV_SHIFT_MS=$$shift $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_ntsc.mp4" "$$media/multi_sync_ntsc.mp4" "$$media/multi_sync_ntsc.mkv"; \
	done; \
	KEYFRAME_NAV_SHIFT_MS=25 $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_60.mkv" "$$media/multi_sync_60.mkv" "$$media/multi_sync_60.mkv"; \
	for order in "mkv mp4" "mp4 mkv"; do \
		set -- $$order; \
		KEYFRAME_NAV_SHIFT_MS=25 $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_60.mp4" "$$media/multi_sync_60.$$1" "$$media/multi_sync_60.$$2"; \
		for shift in -50 50; do \
			HALF_RATE_RIGHTS=1 KEYFRAME_NAV_SHIFT_MS=$$shift $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_left_30.mp4" "$$media/multi_sync_60.$$1" "$$media/multi_sync_60.$$2"; \
		done; \
	done; \
	for shift in 49 51; do \
		HALF_RATE_RIGHTS=1 KEYFRAME_NAV_SHIFT_MS=$$shift $$wrap ./$(integration_bin) quantized-sync "$$media/multi_sync_left_30.mp4" "$$media/multi_sync_60.mkv" "$$media/multi_sync_60.mp4"; \
	done; \
	for shift in -19 19; do \
		KEYFRAME_NAV_SHIFT_MS=$$shift $$wrap ./$(integration_bin) multi-right-sync "$$media/seek_left_25.mp4" "$$media/multi_sync_right0_25.mp4" "$$media/multi_sync_right1_25.mp4"; \
	done; \
	for shift in -16 16; do \
		KEYFRAME_NAV_SHIFT_MS=$$shift $$wrap ./$(integration_bin) mixed-rate-keyframes "$$media/seek_left_25.mp4" "$$media/multi_sync_60.mp4" "$$media/multi_sync_24.mp4"; \
	done; \
	$$wrap ./$(integration_bin) shift-across-tab "$$media/seek_left_25.mp4" "$$media/multi_sync_right0_25.mp4" "$$media/multi_sync_60.mp4"; \
	$$wrap ./$(integration_bin) empty-crop "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"

integration_navigation = \
	echo "Running $(integration_bin) time-shift-sync"; \
	$$wrap ./$(integration_bin) time-shift-sync "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
	echo "Running $(integration_bin) shared-decoder-eof"; \
	$$wrap ./$(integration_bin) shared-decoder-eof "$$media/left_25.mp4"; \
	echo "Running $(integration_bin) unequal-duration-loop with each input shorter"; \
	$$wrap ./$(integration_bin) unequal-duration-loop "$$media/left_25.mp4" "$$media/seek_right_25.mp4"; \
	$$wrap ./$(integration_bin) unequal-duration-loop "$$media/seek_left_25.mp4" "$$media/right0_25.mp4"; \
	echo "Running $(integration_bin) frame-navigation"; \
	$$wrap ./$(integration_bin) frame-navigation "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
	echo "Running $(integration_bin) startup-forward-seek"; \
	$$wrap ./$(integration_bin) startup-forward-seek "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
	echo "Running $(integration_bin) startup-keyframe"; \
	$$wrap ./$(integration_bin) startup-keyframe "$$media/seek_left_gop25.mp4" "$$media/seek_right_gop25.mp4"; \
	if [ -f "$$media/kf_left_gop50.mp4" ] && [ -f "$$media/kf_right_gop50.mp4" ]; then \
		echo "Running $(integration_bin) keyframe-navigation"; \
		$$wrap ./$(integration_bin) keyframe-navigation "$$media/kf_left_gop50.mp4" "$$media/kf_right_gop50.mp4"; \
	else \
		echo "SKIP keyframe-navigation (libx264 GOP fixtures unavailable)"; \
	fi; \
	echo "Running $(integration_bin) keyframe-navigation-eof (longer input on each side)"; \
	$$wrap ./$(integration_bin) keyframe-navigation-eof "$$media/seek_left_gop25.mp4" "$$media/kf_short_gop25.mp4"; \
	$$wrap ./$(integration_bin) keyframe-navigation-eof "$$media/kf_short_gop25.mp4" "$$media/seek_left_gop25.mp4"; \
	echo "Running $(integration_bin) keyframe-navigation-eof-recovery"; \
	$$wrap ./$(integration_bin) keyframe-navigation-eof-recovery "$$media/seek_left_gop25.mp4" "$$media/kf_short_with_audio.mkv"; \
	echo "Checking keyframe recovery with a drained inactive right"; \
	$$wrap ./$(integration_bin) keyframe-navigation-eof-recovery "$$media/seek_left_gop25.mp4" "$$media/seek_right_gop25.mp4" "$$media/kf_short_with_audio.mkv"; \
	echo "Running $(integration_bin) keyframe-navigation-gop25"; \
	$$wrap ./$(integration_bin) keyframe-navigation-gop25 "$$media/seek_left_gop25.mp4" "$$media/seek_right_gop25.mp4"; \
	echo "Running $(integration_bin) keyframe-navigation-gop25 (nonzero video start)"; \
	KEYFRAME_NAV_EXPECT_START_MS=20 $$wrap ./$(integration_bin) keyframe-navigation-gop25 "$$media/kf_start_offset_left_50.mp4" "$$media/kf_start_offset_right_50.mp4"; \
	if [ -f "$$media/kf_asym_left_gop25.mp4" ] && [ -f "$$media/kf_asym_right_gop50.mp4" ]; then \
		echo "Running $(integration_bin) keyframe-navigation-asymmetric (left GOP25)"; \
		$$wrap ./$(integration_bin) keyframe-navigation-asymmetric "$$media/kf_asym_left_gop25.mp4" "$$media/kf_asym_right_gop50.mp4"; \
		echo "Running $(integration_bin) keyframe-navigation-asymmetric (reversed)"; \
		$$wrap ./$(integration_bin) keyframe-navigation-asymmetric "$$media/kf_asym_right_gop50.mp4" "$$media/kf_asym_left_gop25.mp4"; \
	else \
		echo "SKIP keyframe-navigation-asymmetric (libx264 GOP fixtures unavailable)"; \
	fi; \
	if [ -f "$$media/kf_union_left_48.mp4" ] && [ -f "$$media/kf_union_right_sparse_48.mp4" ]; then \
		echo "Running $(integration_bin) clipboard-seek (synthetic 48 fps)"; \
		$$wrap ./$(integration_bin) clipboard-seek "$$media/kf_union_left_48.mp4" "$$media/kf_union_right_sparse_48.mp4"; \
		echo "Running $(integration_bin) keyframe-navigation-union-time-shift (synthetic dense-left)"; \
		KEYFRAME_NAV_SHIFT_MS=40 KEYFRAME_NAV_WARMUP_D=0 KEYFRAME_NAV_STEPS=3 \
			$$wrap ./$(integration_bin) keyframe-navigation-union-time-shift \
			"$$media/kf_union_left_48.mp4" "$$media/kf_union_right_sparse_48.mp4"; \
		echo "Running $(integration_bin) keyframe-navigation-union-time-shift (synthetic sparse-left reversed)"; \
		KEYFRAME_NAV_SHIFT_MS=40 KEYFRAME_NAV_WARMUP_D=0 KEYFRAME_NAV_STEPS=3 \
			$$wrap ./$(integration_bin) keyframe-navigation-union-time-shift \
			"$$media/kf_union_right_sparse_48.mp4" "$$media/kf_union_left_48.mp4"; \
	else \
		echo "SKIP keyframe-navigation-union-time-shift (union GOP fixtures unavailable)"; \
	fi; \
	echo "Running $(integration_bin) buffer-forward-only"; \
	$$wrap ./$(integration_bin) buffer-forward-only "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
	echo "Running $(integration_bin) buffer-pingpong"; \
	$$wrap ./$(integration_bin) buffer-pingpong "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"

integration_display = \
	echo "Running $(integration_bin) crop-copy"; \
	$$wrap ./$(integration_bin) crop-copy "$$media/crop_left_320.mp4" "$$media/crop_right0_640.mp4" "$$media/crop_right1_320.mp4" "$$media/crop_right2_160.mp4"; \
	echo "Running $(integration_bin) interactive-crop"; \
	$$wrap ./$(integration_bin) interactive-crop "$$media/crop_left_320.mp4" "$$media/crop_right1_320.mp4"; \
	$$wrap ./$(integration_bin) vfr-loop "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
	if [ -n "$(integration_wrap_seek)" ]; then \
		$$wrap ./$(integration_bin) pictures-filtered "$$media/multi_sync_60.mp4" "$$media/pictures_60.mp4"; \
		$$wrap ./$(integration_bin) pictures-native "$$media/catchup_24.mp4" "$$media/pictures_120.mp4"; \
		$$wrap ./$(integration_bin) pictures-difference "$$media/pictures_60.mp4" "$$media/black_24.mp4"; \
		for scenario in failed-undo failed-restore fps fps-catchup; do \
			$$wrap ./$(integration_bin) $$scenario "$$media/seek_left_25.mp4" "$$media/seek_right_25.mp4"; \
		done; \
	fi; \
	echo "Running $(integration_bin) dynamic-swap"; \
	$$wrap ./$(integration_bin) dynamic-swap "$$media/dynamic_left_43.mp4" "$$media/dynamic_right_169.mp4"

.PHONY: stress
stress: $(integration_bin)
	@set -e; \
	if command -v timeout >/dev/null 2>&1 && timeout --version >/dev/null 2>&1; then \
		wrap="timeout $(stress_timeout_s)s"; \
	else \
		wrap=""; \
	fi; \
	runs="$(stress_runs)"; \
	media=$$(mktemp -d); \
	trap 'rm -rf "$$media"' EXIT; \
	echo "Generating stress fixtures in $$media"; \
	tests/generate_integration_media.sh "$$media" --stress; \
	i=1; \
	while [ "$$i" -le "$$runs" ]; do \
		echo "Running $(integration_bin) seek-burst-forward $$i/$$runs"; \
		STRESS_ITERATION=$$i $$wrap ./$(integration_bin) seek-burst-forward "$$media/stress_left_25.mp4" "$$media/stress_right_25.mp4"; \
		echo "Running $(integration_bin) seek-burst-mixed $$i/$$runs"; \
		STRESS_ITERATION=$$i $$wrap ./$(integration_bin) seek-burst-mixed "$$media/stress_left_25.mp4" "$$media/stress_right_25.mp4"; \
		i=$$((i + 1)); \
	done

.PHONY: check-one
check-one: tests/test_$(TEST)$(EXE)
	./tests/test_$(TEST)$(EXE)
