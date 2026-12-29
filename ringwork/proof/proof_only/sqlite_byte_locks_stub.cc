// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the kernel does with the locks of two open files on the bytes that
// SQLite locks (fcntl(2), "Open file description locks"). gtest runs the proof
// against the kernel itself. A call may also fail and change nothing.
#include <fcntl.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "ringwork/proof/sqlite_lock_steps.h"
#include "ringwork/sqlite_byte_locks.h"

namespace co {
namespace {

// PENDING_BYTE in os.h of SQLite 3.53.4.
constexpr off_t kPending = 0x40000000;
constexpr off_t kSharedCount = 510;  // SHARED_SIZE there

struct Parts {
  bool pending;
  bool reserved;
  bool shared;
};

// Which parts the range is, with none cut in two.
Parts PartsOf(off_t first, off_t count) {
  if (first == 0) {
    bedrock::Check(count == 0, "a range that begins at 0 is the whole file");
    return {.pending = true, .reserved = true, .shared = true};
  }
  if (first == kPending + 2) {
    bedrock::Check(count == kSharedCount, "the shared range is locked whole");
    return {.pending = false, .reserved = false, .shared = true};
  }
  if (first == kPending + 1) {
    bedrock::Check(count == 1, "the reserved byte alone");
    return {.pending = false, .reserved = true, .shared = false};
  }
  bedrock::Check(first == kPending && (count == 1 || count == 2),
                 "the pending byte, or that and the reserved one");
  return {.pending = true, .reserved = count == 2, .shared = false};
}

size_t IndexOf(const bedrock::FileDescriptor &fd) {
  bool first = &fd == g_sqlite_lock_kernel.files[0];
  bedrock::Check(first || &fd == g_sqlite_lock_kernel.files[1],
                 "a file of the two");
  return first ? 0 : 1;
}

// Whether a lock of `type` cannot be beside one of `other`.
bool Conflict(LockType type, LockType other) {
  return type != F_UNLCK && other != F_UNLCK &&
         (type == F_WRLCK || other == F_WRLCK);
}

bool InTheWay(const Parts &parts, LockType type, const SqliteLocks &other) {
  return (parts.pending && Conflict(type, other.pending)) ||
         (parts.reserved && Conflict(type, other.reserved)) ||
         (parts.shared && Conflict(type, other.shared));
}

}  // namespace

absl::Status LockBytes(const bedrock::FileDescriptor &fd, LockType type,
                       off_t first, off_t count) {
  SqliteLockKernel &kernel = g_sqlite_lock_kernel;
  size_t index = IndexOf(fd);
  Parts parts = PartsOf(first, count);
  if (kernel.may_fail && bedrock::Either("a call fails")) {
    kernel.failed = true;
    return bedrock::ErrnoToStatus(EIO, "");
  }
  if (InTheWay(parts, type, kernel.locks.at(1 - index))) {
    return bedrock::ErrnoToStatus(EAGAIN, "");
  }
  SqliteLocks &locks = kernel.locks.at(index);
  if (parts.pending) locks.pending = type;
  if (parts.reserved) locks.reserved = type;
  if (parts.shared) locks.shared = type;
  return absl::OkStatus();
}

absl::StatusOr<LockType> LockInTheWay(const bedrock::FileDescriptor &fd,
                                      LockType type, off_t first, off_t count) {
  SqliteLockKernel &kernel = g_sqlite_lock_kernel;
  Parts parts = PartsOf(first, count);
  bedrock::Check(parts.reserved && !parts.pending && !parts.shared,
                 "a question about the reserved byte alone");
  if (kernel.may_fail && bedrock::Either("a question fails")) {
    kernel.failed = true;
    return bedrock::ErrnoToStatus(EIO, "");
  }
  LockType other = kernel.locks.at(1 - IndexOf(fd)).reserved;
  return Conflict(type, other) ? other : static_cast<LockType>(F_UNLCK);
}

}  // namespace co
