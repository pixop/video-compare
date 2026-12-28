#include "pixvqa_process.h"
#include "pixvqa_error.h"

#include <algorithm>
#include <stdexcept>
#ifndef _WIN32
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif
#include "pixvqa/fipc.hpp"

namespace pixvqa_ipc {
namespace {
using namespace std::chrono;

bool absolute(const std::string& path) {
#ifdef _WIN32
  return (path.size() >= 3 && path[1] == ':' && (path[2] == '/' || path[2] == '\\')) || path.compare(0, 2, "\\\\") == 0;
#else
  return !path.empty() && path.front() == '/';
#endif
}

std::string resolve(const std::string& override_path) {
  // Always supply a path to SDL. In particular, do not let CreateProcess
  // select a program from the directory containing the videos.
  if (!override_path.empty()) {
    if (absolute(override_path)) {
      return override_path;
    }

    char* cwd = SDL_GetCurrentDirectory();
    if (!cwd) {
      throw WorkerError(ErrorCode::Launch, SDL_GetError());
    }

    const std::string path = std::string(cwd) + override_path;

    SDL_free(cwd);

    return path;
  }

#ifdef _WIN32
  const char separator = ';';
  const char* name = "/pixvqa.exe";
#else
  const char separator = ':';
  const char* name = "/pixvqa";
#endif

  const char* env = SDL_getenv("PATH");
  const std::string path = env ? env : "";
  size_t start = 0;

  while (start < path.size()) {
    const auto end = path.find(separator, start);
    const auto dir = path.substr(start, end - start);

    if (absolute(dir)) {
      const auto candidate = dir + name;
      SDL_PathInfo info{};

      if (SDL_GetPathInfo(candidate.c_str(), &info) && info.type == SDL_PATHTYPE_FILE) {
#ifndef _WIN32
        if (access(candidate.c_str(), X_OK) == 0)
#endif

          return candidate;
      }
    }

    if (end == std::string::npos) {
      break;
    }

    start = end + 1;
  }

  throw WorkerError(ErrorCode::NotFound, "pixvqa not found on PATH. Install PixVQA or supply --pixvqa PATH");
}

// Wait in short, cancellable slices. Sleeping a millisecond per full pipe
// costs seconds at 4K on systems with small kernel pipe buffers.
void wait_for_io(SDL_IOStream* stream, bool writing) {
#ifndef _WIN32
  const auto props = SDL_GetIOProperties(stream);
  const int fd = static_cast<int>(SDL_GetNumberProperty(props, SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1));

  if (fd >= 0) {
    pollfd descriptor{fd, static_cast<short>(writing ? POLLOUT : POLLIN), 0};
    poll(&descriptor, 1, 10);

    return;
  }
#else
  (void)stream;
  (void)writing;
#endif

  SDL_Delay(1);
}

}  // namespace

Process::Process(const Deadline& interrupt_at) : interrupt_at_(interrupt_at) {
#ifndef _WIN32
  // A worker can exit during a write. Block SIGPIPE only on this private
  // thread for its lifetime, without changing the player's signal handlers.
  sigset_t blocked;
  sigemptyset(&blocked);
  sigaddset(&blocked, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
#endif
}

Process::~Process() {
  close(true);
}

bool Process::running() {
  if (process_ && SDL_WaitProcess(process_, false, nullptr)) {
    close(false);
  }

  return process_ != nullptr;
}

std::string Process::open(const std::string& executable, bool diagnostics) {
  check(Clock::time_point::max(), "startup");

  const auto path = resolve(executable);
  const char* args[] = {path.c_str(), "--frame-ipc-worker", nullptr};

  // Keep the worker's diagnostics separate from the player's messages.
  // Never redirect stderr into stdout, which carries the frame protocol.
  const auto props = SDL_CreateProperties();

  if (props) {
    if (SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, args) && SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_APP) &&
        SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP) && SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, diagnostics ? SDL_PROCESS_STDIO_INHERITED : SDL_PROCESS_STDIO_NULL)) {
      process_ = SDL_CreateProcessWithProperties(props);
    }

    SDL_DestroyProperties(props);
  }

  if (!process_) {
    throw WorkerError(ErrorCode::Launch, "could not launch " + path + ": " + SDL_GetError());
  }

  input_ = SDL_GetProcessInput(process_);
  output_ = SDL_GetProcessOutput(process_);

  if (!input_ || !output_) {
    throw WorkerError(ErrorCode::Launch, "missing worker pipes");
  }

  return path;
}

void Process::check(Clock::time_point deadline, const char* operation) const {
  const auto now = Clock::now();

  if (now >= interrupt_at_.load()) {
    throw WorkerError(ErrorCode::Cancelled, "cancelled");
  }

  if (now >= deadline) {
    throw WorkerError(ErrorCode::Timeout, std::string("worker timed out during ") + operation);
  }
}

void Process::send(const std::string& control, Clock::time_point deadline) {
  write(reinterpret_cast<const uint8_t*>(control.data()), control.size(), deadline - Clock::now());
}

void Process::write(const uint8_t* pixels, size_t size, Clock::duration inactivity) {
  auto deadline = Clock::now() + inactivity;

  while (size) {
    check(deadline, "transfer");

    const auto written = SDL_WriteIO(input_, pixels, std::min<size_t>(size, 65536));

    if (written == 0) {
      if (SDL_GetIOStatus(input_) != SDL_IO_STATUS_NOT_READY) {
        throw WorkerError(ErrorCode::WorkerStopped, "worker closed its input");
      }

      wait_for_io(input_, true);
      continue;
    }

    pixels += written;
    size -= written;
    deadline = Clock::now() + inactivity;
  }
}

std::string Process::line(Clock::time_point deadline) {
  for (;;) {
    check(deadline, "reply");

    const auto end = pending_.find('\n');
    if (end != std::string::npos) {
      std::string result = pending_.substr(0, end);
      pending_.erase(0, end + 1);

      return result;
    }

    if (pending_.size() > fipc::max_line) {
      throw std::runtime_error("worker sent an oversized record");
    }

    char buffer[1024];

    const auto bytes = SDL_ReadIO(output_, buffer, sizeof(buffer));

    if (bytes) {
      pending_.append(buffer, bytes);
    } else {
      if (SDL_GetIOStatus(output_) != SDL_IO_STATUS_NOT_READY) {
        throw WorkerError(ErrorCode::WorkerStopped, "worker exited before completing its reply");
      }

      wait_for_io(output_, false);
    }
  }
}

void Process::close(bool graceful) {
  if (!process_) {
    return;
  }

  auto wait = [&](int ms) {
    const auto deadline = Clock::now() + milliseconds(ms);

    while (!SDL_WaitProcess(process_, false, nullptr)) {
      if (Clock::now() >= deadline) {
        return false;
      }

      SDL_Delay(2);
    }

    return true;
  };

  if (graceful && input_) {
    // One small nonblocking write. The interrupt deadline may already have passed.
    constexpr char quit[] = "FIPC/3 QUIT\n";
    SDL_WriteIO(input_, quit, sizeof(quit) - 1);
  }

  if (!wait(graceful ? 150 : 0)) {
    SDL_KillProcess(process_, true);
    wait(1000);
  }

  SDL_DestroyProcess(process_);

  process_ = nullptr;
  input_ = output_ = nullptr;

  pending_.clear();
}

}  // namespace pixvqa_ipc
