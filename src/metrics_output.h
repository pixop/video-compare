#pragma once

#include <string>

namespace pixvqa_ipc {
enum class ErrorCode;
struct Result;
}  // namespace pixvqa_ipc

namespace metrics {
struct Options;

std::string console_report(const pixvqa_ipc::Result& result, const Options& options, bool verbose);
std::string result_message(const pixvqa_ipc::Result& result, const Options& options);
std::string failure_message(pixvqa_ipc::ErrorCode code);
std::string preload_message(const pixvqa_ipc::Result& result, bool verbose);

}  // namespace metrics
