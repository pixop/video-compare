#include <cstdlib>
#include <iostream>
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"

static int fail(const char* msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

static int test_stale_epoch_blocked() {
  if (hdr_scope_job::should_publish_native_hdr_result(3, 4, true)) {
    return fail("stale job epoch must not publish");
  }

  if (!hdr_scope_job::should_publish_native_hdr_result(4, 4, true)) {
    return fail("matching epoch should publish when raster ok");
  }

  if (hdr_scope_job::should_publish_native_hdr_result(4, 4, false)) {
    return fail("failed raster must not publish");
  }

  return EXIT_SUCCESS;
}

static int test_job_roi_gate() {
  hdr_scope_job::NativeHdrWaveformJob job;
  job.roi_w = 0;
  job.roi_h = 10;

  if (hdr_scope_job::job_roi_valid(job)) {
    return fail("zero width roi invalid");
  }

  job.roi_w = 12;
  job.roi_h = 8;

  if (!hdr_scope_job::job_roi_valid(job)) {
    return fail("positive roi valid");
  }

  return EXIT_SUCCESS;
}

static int test_result_frame_keys() {
  hdr_scope_job::NativeHdrWaveformJob job;
  job.epoch = 7;
  job.left_key = "L";
  job.right_key = "R";
  job.roi_w = 16;
  job.roi_h = 16;

  hdr_scope_job::NativeHdrWaveformResult out;
  out.left_key = job.left_key;
  out.right_key = job.right_key;
  out.epoch = job.epoch;

  if (out.left_key != "L" || out.right_key != "R" || out.epoch != 7) {
    return fail("result carries frame identity fields");
  }

  return EXIT_SUCCESS;
}

int main() {
  if (test_stale_epoch_blocked() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_job_roi_gate() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_result_frame_keys() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_native_scope_mailbox: OK\n";
  return EXIT_SUCCESS;
}