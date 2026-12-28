#include <cstdlib>
#include <cstring>
#include <iostream>
#include "hdr_scope_job.h"
#include "video_frame_buffer_pool.h"

static int fail(const char* msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

static AVFrame* alloc_empty_frame() {
  AVFrame* frame = av_frame_alloc();
  return frame;
}

int test_ref_survives_pool_recycle() {
  VideoFrameBufferPool pool;
  AVFrame* live = alloc_empty_frame();

  pool.allocate(live, 64, 64, AV_PIX_FMT_RGB48LE);
  std::memset(live->data[0], 0x11, live->linesize[0] * 64);

  hdr_scope_job::FrameRef held;
  if (!held.adopt_ref(live)) {
    av_frame_free(&live);
    return fail("adopt_ref");
  }

  const uint8_t* held_ptr = held.frame->data[0];

  av_frame_free(&live);

  AVFrame* recycled = alloc_empty_frame();
  pool.allocate(recycled, 64, 64, AV_PIX_FMT_RGB48LE);
  std::memset(recycled->data[0], 0xAA, recycled->linesize[0] * 64);

  av_frame_free(&recycled);

  if (held.frame->data[0] != held_ptr) {
    return fail("held pointer must remain stable");
  }

  if (held.frame->data[0][0] != 0x11) {
    return fail("held bytes must survive pool recycle");
  }

  return EXIT_SUCCESS;
}

int test_independent_refs() {
  AVFrame* a = alloc_empty_frame();
  VideoFrameBufferPool pool;
  pool.allocate(a, 8, 8, AV_PIX_FMT_RGB48LE);
  std::memset(a->data[0], 0x22, a->linesize[0] * 8);

  hdr_scope_job::FrameRef first;
  hdr_scope_job::FrameRef second;

  if (!first.adopt_ref(a) || !second.adopt_ref(a)) {
    av_frame_free(&a);
    return fail("dual adopt_ref");
  }

  first.clear();

  av_frame_free(&a);

  if (second.frame == nullptr || second.frame->data[0][0] != 0x22) {
    return fail("second ref survives first release and producer free");
  }

  return EXIT_SUCCESS;
}

int main() {
  if (test_ref_survives_pool_recycle() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_independent_refs() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_scope_job: OK\n";
  return EXIT_SUCCESS;
}