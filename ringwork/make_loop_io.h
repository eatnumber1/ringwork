// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_MAKE_LOOP_IO_H_
#define RINGWORK_MAKE_LOOP_IO_H_

#include <memory>

#include "absl/functional/any_invocable.h"
#include "absl/status/statusor.h"
#include "bedrock/syscalls.h"
#include "ringwork/io.h"
#include "ringwork/loop_io.h"

namespace co {

// A Ring, or a PollRing if the system refuses this program an io_uring that a
// Ring can use. The arguments are those of Ring::Create. Any other failure,
// such as a lack of memory, is an error.
absl::StatusOr<std::unique_ptr<LoopIo>> MakeLoopIo(
    unsigned entries, Io &blocking, const bedrock::FileDescriptor &wake,
    absl::AnyInvocable<void()> on_wake);

}  // namespace co

#endif  // RINGWORK_MAKE_LOOP_IO_H_
