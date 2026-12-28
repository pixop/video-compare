#pragma once

#include "pixvqa_client.h"

namespace pixvqa_ipc {
namespace response {

// The session checks job IDs, order and requested metrics. These checks cover
// the record contents, including consistency with the input and prior samples.
ModelInfo model(const fipc::Record& reply, const std::string& metric, const std::string& device);
void vmaf(const fipc::Record& reply, Result& result, bool wide, const std::string& distance);
Score sample(const fipc::Record& reply, Result& result, const std::string& side);
void summary(const fipc::Record& reply, Score& score, Result& result, fipc::Schedule schedule, const metrics::Options& options);

}  // namespace response
}  // namespace pixvqa_ipc
