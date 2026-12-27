#pragma once

#include <string>

namespace pixvqa_ipc {
struct Result;
}

namespace metrics {
struct Options;

std::string console_report(const pixvqa_ipc::Result& result, const Options& options, bool verbose);
std::string result_message(const pixvqa_ipc::Result& result, const Options& options);
std::string failure_message(const std::string& reason);
std::string preload_message(const pixvqa_ipc::Result& result, bool verbose);

}  // namespace metrics
