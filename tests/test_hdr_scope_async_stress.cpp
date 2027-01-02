#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>
#include "hdr_scope_job.h"
#include "hdr_scope_waveform_result.h"
#include "video_frame_buffer_pool.h"

static int fail(const char* msg) {
  std::cerr << "FAIL: " << msg << "\n";
  return EXIT_FAILURE;
}

namespace {

struct MiniMailbox {
  std::mutex mutex;
  std::condition_variable cv;

  std::unique_ptr<hdr_scope_job::NativeHdrWaveformJob> pending;
  hdr_scope_job::NativeHdrWaveformResult completed;
  bool completed_ready{false};

  bool stop{false};
  bool in_flight{false};
  std::atomic<uint64_t> epoch{1};
  std::thread worker;

  void start() {
    worker = std::thread([this]() {
      while (true) {
        std::unique_ptr<hdr_scope_job::NativeHdrWaveformJob> job;

        {
          std::unique_lock<std::mutex> lk(mutex);
          cv.wait(lk, [&]() { return stop || pending != nullptr; });

          if (stop) {
            break;
          }

          job = std::move(pending);
          in_flight = true;
        }

        const uint64_t job_epoch = job->epoch;

        std::this_thread::sleep_for(std::chrono::milliseconds(5));

        hdr_scope_job::NativeHdrWaveformResult result;
        result.epoch = job_epoch;
        result.left_key = job->left_key;
        result.right_key = job->right_key;
        result.ok = true;

        const uint64_t live = epoch.load();

        {
          std::lock_guard<std::mutex> lk(mutex);

          in_flight = false;

          if (hdr_scope_job::should_publish_native_hdr_result(job_epoch, live, result.ok)) {
            completed = std::move(result);
            completed_ready = true;
          }

          if (pending != nullptr) {
            cv.notify_all();
          }
        }
      }
    });
  }

  void shutdown() {
    {
      std::lock_guard<std::mutex> lk(mutex);
      stop = true;
    }

    cv.notify_all();

    if (worker.joinable()) {
      worker.join();
    }
  }

  int64_t enqueue_us() {
    auto job = std::make_unique<hdr_scope_job::NativeHdrWaveformJob>();
    job->epoch = epoch.load();
    job->left_key = "L";
    job->right_key = "R";
    job->roi_w = 16;
    job->roi_h = 16;

    const auto t0 = std::chrono::steady_clock::now();

    {
      std::lock_guard<std::mutex> lk(mutex);
      pending = std::move(job);
    }

    cv.notify_all();

    const auto t1 = std::chrono::steady_clock::now();

    return std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
  }
};

AVFrame* make_rgb48_frame(VideoFrameBufferPool& pool, const int w, const int h, const uint8_t fill) {
  AVFrame* frame = av_frame_alloc();
  pool.allocate(frame, w, h, AV_PIX_FMT_RGB48LE);
  std::memset(frame->data[0], fill, static_cast<size_t>(frame->linesize[0]) * static_cast<size_t>(h));

  return frame;
}

}  // namespace

static int test_mailbox_single_pending() {
  MiniMailbox box;

  // Use different generations and do not let the worker consume the test
  // jobs: this isolates replacement behavior from thread scheduling.
  box.enqueue_us();
  box.epoch.store(2);
  box.enqueue_us();

  std::lock_guard<std::mutex> lk(box.mutex);

  if (!box.pending || box.pending->epoch != 2 || box.in_flight) {
    return fail("pending slot should hold only the newest job");
  }

  return EXIT_SUCCESS;
}

static int test_producer_60hz_enqueue_latency() {
  MiniMailbox box;
  box.start();

  std::vector<int64_t> enqueue_times;
  enqueue_times.reserve(60);

  for (int i = 0; i < 60; ++i) {
    enqueue_times.push_back(box.enqueue_us());
    std::this_thread::sleep_for(std::chrono::microseconds(16667));
  }

  int64_t max_enqueue = 0;

  for (const int64_t us : enqueue_times) {
    max_enqueue = std::max(max_enqueue, us);
  }

  box.shutdown();

  std::cout << "HDR scope stress: 60Hz enqueue max=" << max_enqueue << " us\n";
  return EXIT_SUCCESS;
}

static int test_stale_after_epoch_bump() {
  MiniMailbox box;
  box.start();
  box.enqueue_us();
  box.epoch.fetch_add(1);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  bool published = false;

  {
    std::lock_guard<std::mutex> lk(box.mutex);
    published = box.completed_ready;
  }

  box.shutdown();

  if (published) {
    return fail("result completed after invalidation must not be marked ready");
  }

  return EXIT_SUCCESS;
}

static int test_pool_reuse_while_ref_held() {
  VideoFrameBufferPool pool;
  hdr_scope_job::FrameRef held;

  {
    AVFrame* first = make_rgb48_frame(pool, 32, 32, 0x5A);

    if (!held.adopt_ref(first)) {
      av_frame_free(&first);
      return fail("adopt_ref first");
    }

    const uint8_t* pinned = held.frame->data[0];

    av_frame_free(&first);

    AVFrame* second = make_rgb48_frame(pool, 32, 32, 0xA5);

    av_frame_free(&second);

    if (held.frame->data[0] != pinned) {
      return fail("pinned buffer must not move while ref held");
    }

    if (held.frame->data[0][0] != 0x5A) {
      return fail("pinned bytes must not be overwritten by pool recycle");
    }
  }

  return EXIT_SUCCESS;
}

int main() {
  if (test_mailbox_single_pending() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_producer_60hz_enqueue_latency() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_stale_after_epoch_bump() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }
  if (test_pool_reuse_while_ref_held() != EXIT_SUCCESS) {
    return EXIT_FAILURE;
  }

  std::cout << "test_hdr_scope_async_stress: OK\n";
  return EXIT_SUCCESS;
}