// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_COMPUTE_H_
#define RINGWORK_COMPUTE_H_

#include <cstdint>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "bedrock/compute_line.h"
#include "bedrock/compute_queue.h"
#include "ringwork/co.h"

namespace co {

// Waits for `call`, which uses a core and would keep every other coroutine of
// this thread waiting. A thread of `queue` makes it when there is room for it.
// Of `how_soon` and `memory`, see bedrock/compute_queue.h.
//
// An error means that the request was cancelled before the call began, and it
// never runs then. One that has begun runs to its end.
Co<absl::Status> Compute(bedrock::ComputeQueue &queue,
                         bedrock::Urgency how_soon, uint64_t memory,
                         absl::FunctionRef<void()> call);

}  // namespace co

#endif  // RINGWORK_COMPUTE_H_
