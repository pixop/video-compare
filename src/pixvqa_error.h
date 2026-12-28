#pragma once

#include <stdexcept>
#include <string>

namespace pixvqa_ipc {

// The UI uses the code. Verbose output and reports retain the full diagnostic.
enum class ErrorCode {
  None, Other, NotFound, Launch, IncompatibleWorker, FrameLimit, Timeout, WorkerStopped,
  SnapshotTooLarge, PictureTooLarge, ReferenceColor, TestColor, ComparisonChanged, Cancelled
};

struct Error {
  ErrorCode code{ErrorCode::None};
  std::string detail;

  bool empty() const { return code == ErrorCode::None; }
};

// The worker thread catches transport and negotiation errors at the job boundary.
struct WorkerError : std::runtime_error {
  WorkerError(ErrorCode code, const std::string& detail) : std::runtime_error(detail), code(code) {}
  ErrorCode code;
};

}  // namespace pixvqa_ipc
