#include "row_workers.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <exception>
#include <stdexcept>

namespace {

constexpr int worker_count = 8;
constexpr int row_count = 67;

void expect(const bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void test_back_to_back_jobs() {
  RowWorkers workers(worker_count);
  std::atomic<int> empty_calls{0};

  workers.run_static(0, [&](int, int) { ++empty_calls; });
  workers.run_dynamic(-1, [&](int, int) { ++empty_calls; }, 1);
  expect(empty_calls == 0, "empty jobs must not invoke callbacks");

  for (int repeat = 0; repeat < 100; ++repeat) {
    std::atomic<int> short_calls{0};

    workers.run_static(1, [&](int start, int end) {
      if (start == 0 && end == 1) {
        ++short_calls;
      }
    });

    std::array<std::atomic<int>, worker_count> slices{};

    for (auto& count : slices) {
      std::atomic_init(&count, 0);
    }

    std::atomic<int> invalid_slices{0};

    workers.run_static_indexed(row_count, [&](int start, int end, int index) {
      if (index < 0 || index >= worker_count) {
        ++invalid_slices;
        return;
      }

      ++slices[index];

      if (start != index * row_count / worker_count || end != (index + 1) * row_count / worker_count) {
        ++invalid_slices;
      }
    });

    expect(short_calls == 1, "short job must run once");

    for (const auto& calls : slices) {
      expect(calls == 1, "each worker must run exactly one static slice");
    }

    expect(invalid_slices == 0, "static slices must partition the rows");

    std::array<std::atomic<int>, row_count> indexed_rows{};

    for (auto& count : indexed_rows) {
      std::atomic_init(&count, 0);
    }

    std::atomic<int> invalid_blocks{0};

    workers.run_dynamic_indexed(
        row_count,
        [&](int start, int end, int index) {
          if (index < 0 || index >= worker_count || start < 0 || start >= end || end > row_count) {
            ++invalid_blocks;
            return;
          }

          for (int row = start; row < end; ++row) {
            ++indexed_rows[row];
          }
        },
        3);

    expect(invalid_blocks == 0, "dynamic blocks must stay in range");

    for (const auto& visits : indexed_rows) {
      expect(visits == 1, "indexed dynamic jobs must visit each row once");
    }

    std::array<std::atomic<int>, row_count> rows{};

    for (auto& count : rows) {
      std::atomic_init(&count, 0);
    }

    workers.run_dynamic(
        row_count,
        [&](int start, int end) {
          if (start < 0 || start >= end || end > row_count) {
            ++invalid_blocks;
            return;
          }

          for (int row = start; row < end; ++row) {
            ++rows[row];
          }
        },
        0);

    expect(invalid_blocks == 0, "default dynamic blocks must stay in range");

    for (const auto& visits : rows) {
      expect(visits == 1, "dynamic jobs must visit each row once with the default block size");
    }
  }
}

}  // namespace

int main() {
  try {
    test_back_to_back_jobs();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }

  std::puts("RowWorkers tests passed");
  return 0;
}
