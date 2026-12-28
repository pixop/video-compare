#pragma once

#include <SDL3/SDL.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace pixvqa_ipc {

// Owned by the client thread. Never race SDL process destruction against I/O.
class Process {
 public:
  using Clock = std::chrono::steady_clock;
  using Deadline = std::atomic<Clock::time_point>;

  explicit Process(const Deadline& interrupt_at);
  ~Process();
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;

  std::string open(const std::string& executable, bool diagnostics);
  bool running();
  bool cancelling() const { return interrupt_at_.load() != Clock::time_point::max(); }
  void send(const std::string& control, Clock::time_point deadline);
  void write(const uint8_t* pixels, size_t size, Clock::duration inactivity);
  std::string line(Clock::time_point deadline);
  void close(bool graceful);

 private:
  void check(Clock::time_point deadline, const char* operation) const;
  const Deadline& interrupt_at_;
  SDL_Process* process_{nullptr};
  SDL_IOStream* input_{nullptr};
  SDL_IOStream* output_{nullptr};
  std::string pending_;
};

}  // namespace pixvqa_ipc
