// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/make_loop_io.h"

#include <cerrno>
#include <memory>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "bedrock/fd.h"
#include "ringwork/io.h"
#include "ringwork/loop_io.h"
#include "ringwork/poll_ring.h"
#include "ringwork/ring.h"

namespace co {
namespace {

// Whether `status`, of the smallest ring, says that no ring can be had here.
bool IsRefused(const absl::Status &status) {
  switch (bedrock::CarriedErrno(status)) {
    case ENOSYS:  // no io_uring in the kernel
    case EPERM:   // kernel.io_uring_disabled, or a container's filter
    case EACCES:  // a security module
    case EINVAL:  // a kernel older than the flags that Ring asks for
      return true;
    default:
      return absl::IsUnimplemented(status);
  }
}

}  // namespace

absl::StatusOr<std::unique_ptr<LoopIo>> MakeLoopIo(
    unsigned entries, Io &blocking, const bedrock::FileDescriptor &wake,
    absl::AnyInvocable<void()> on_wake) {
  // A ring of its own to ask with, so that a wrong `entries` is an error and
  // not taken for a refusal.
  absl::Status asked = Ring::Create(1, blocking, wake, [] {}).status();
  if (IsRefused(asked)) {
    return std::make_unique<PollRing>(blocking, wake, std::move(on_wake));
  }
  RETURN_IF_ERROR(asked);
  return Ring::Create(entries, blocking, wake, std::move(on_wake));
}

}  // namespace co
