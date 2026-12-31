#include "click_landing.h"

#include <cstdint>
#include <iostream>
#include <memory>
#include <vector>

struct Frame {
  int64_t pts;
};

int main() {
  using Ptr = std::unique_ptr<Frame>;
  ClickLanding<Ptr> landing;
  std::vector<int64_t> received;
  const auto push = [&](Ptr frame) {
    received.push_back(frame->pts);
    return true;
  };
  const auto submit = [&](int64_t pts) { return landing.submit(std::make_unique<Frame>(Frame{pts}), push); };

  int failures = 0;
  const auto expect = [&](const char* label, const std::vector<int64_t>& expected) {
    if (received != expected) {
      std::cerr << "FAIL " << label << '\n';
      ++failures;
    }
    received.clear();
  };

  submit(0);
  expect("ordinary playback", {0});

  landing.start(20);
  for (auto pts : {0, 10, 20, 30}) {
    submit(pts);
  }
  expect("discard preroll and resume playback", {20, 30});

  landing.start(55);
  submit(40);
  submit(70);
  expect("prefer the earlier frame on a tie without losing the next one", {40, 70});

  landing.start(62);
  submit(40);
  submit(70);
  expect("variable spacing", {70});

  landing.start(99);
  submit(70);
  submit(90);
  landing.finish(push);
  landing.finish(push);
  expect("end of stream", {90});

  landing.start(100);
  submit(90);
  landing.start(3);
  submit(0);
  submit(10);
  expect("subsequent seek drops the pending frame", {0, 10});

  landing.start(100);
  submit(90);
  landing.reset();
  submit(10);
  expect("cancel", {10});

  landing.start(1);
  submit(0);
  if (landing.submit(std::make_unique<Frame>(Frame{3}), [](Ptr) { return false; })) {
    std::cerr << "FAIL aborted queue push\n";
    ++failures;
  }
  return failures ? 1 : 0;
}
