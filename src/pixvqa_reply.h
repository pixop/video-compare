#pragma once

#include "pixvqa_client.h"

namespace pixvqa_ipc {
namespace response {

// The session checks job IDs, order and requested metrics. These checks cover
// the record contents, including consistency with the input and prior samples.
ModelInfo model(const fipc::Record& reply, const fipc::Metric& metric, const std::string& device);
void plan(const fipc::Record& reply, Score& score, uint64_t count, const Result& result);
void sample(const fipc::Record& reply, Score& score, Result& result, bool exporting);
void summary(const fipc::Record& reply, Score& score, Result& result, const metrics::Options& options);

}  // namespace response
}  // namespace pixvqa_ipc
