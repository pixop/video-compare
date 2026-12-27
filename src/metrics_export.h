#pragma once

#include <atomic>
#include <functional>
#include "metrics_options.h"

namespace pixvqa_ipc { struct Result; }

namespace metrics {

// Called on the IPC thread after DONE, or after a terminal worker error.
// Publish only closed files. seal() arbitrates cancellation with the UI.
void write_export(pixvqa_ipc::Result& result, const Options& options, const std::atomic<bool>& interrupted,
                  const std::function<bool()>& seal);

}  // namespace metrics
