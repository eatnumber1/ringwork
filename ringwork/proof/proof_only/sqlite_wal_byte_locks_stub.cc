// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the kernel does with the locks of two open files on the bytes of a log's
// index (fcntl(2), "Open file description locks"). gtest runs the proof against
// the kernel itself. A call may also fail and change nothing.
#include <fcntl.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "ringwork/proof/sqlite_wal_lock_steps.h"
#include "ringwork/sqlite_byte_locks.h"

namespace co {
namespace {

constexpr off_t kFirst = 120;  // WALINDEX_LOCK_OFFSET in wal.c, SQLite 3.53.4

unsigned BitsOf(off_t first, off_t count) {
  bedrock::Check(
      first >= kFirst && count >= 1 && first + count <= kFirst + kWalLocks,
      "the bytes of the locks alone");
  return ((1U << static_cast<unsigned>(count)) - 1)
         << static_cast<unsigned>(first - kFirst);
}

size_t IndexOf(const bedrock::FileDescriptor &fd) {
  bool first = &fd == g_sqlite_wal_kernel.files[0];
  bedrock::Check(first || &fd == g_sqlite_wal_kernel.files[1],
                 "a file of the two");
  return first ? 0 : 1;
}

// Those of `bits` that `other` has in the way of a lock of `type`.
unsigned InTheWay(LockType type, unsigned bits, const WalLocks &other) {
  if (type == F_UNLCK) return 0;
  return bits & (type == F_WRLCK ? other.read | other.write : other.write);
}

// Before a call of the first one, the other may begin or end to use the file,
// as SqliteWalLocks does that: it shares the lock only once it has emptied what
// is stale, which it does with the lock of its own.
void MayMove() {
  SqliteWalKernel &kernel = g_sqlite_wal_kernel;
  if (!kernel.other_moves || !bedrock::Either("the other one moves")) return;
  const WalLocks &own = kernel.locks[0];
  WalLocks &other = kernel.locks[1];
  bool nobody = ((own.read | own.write) & kInUse) == 0;
  other.read &= ~kInUse;
  other.write &= ~kInUse;
  if (bedrock::Either("empties it")) {
    if (nobody) other.write |= kInUse;
  } else if (bedrock::Either("uses it") && (own.write & kInUse) == 0) {
    if (kernel.stale && !nobody) return;
    kernel.stale = false;
    other.read |= kInUse;
  }
}

}  // namespace

absl::Status LockBytes(const bedrock::FileDescriptor &fd, LockType type,
                       off_t first, off_t count) {
  SqliteWalKernel &kernel = g_sqlite_wal_kernel;
  size_t index = IndexOf(fd);
  unsigned bits = BitsOf(first, count);
  MayMove();
  if (kernel.may_fail && bedrock::Either("a call fails")) {
    kernel.failed = true;
    return bedrock::ErrnoToStatus(EIO, "");
  }
  if (InTheWay(type, bits, kernel.locks.at(1 - index)) != 0) {
    return bedrock::ErrnoToStatus(EAGAIN, "");
  }
  WalLocks &locks = kernel.locks.at(index);
  locks.read = (locks.read & ~bits) | (type == F_RDLCK ? bits : 0);
  locks.write = (locks.write & ~bits) | (type == F_WRLCK ? bits : 0);
  return absl::OkStatus();
}

absl::StatusOr<LockType> LockInTheWay(const bedrock::FileDescriptor &fd,
                                      LockType type, off_t first, off_t count) {
  SqliteWalKernel &kernel = g_sqlite_wal_kernel;
  unsigned bits = BitsOf(first, count);
  MayMove();
  if (kernel.may_fail && bedrock::Either("a question fails")) {
    kernel.failed = true;
    return bedrock::ErrnoToStatus(EIO, "");
  }
  const WalLocks &other = kernel.locks.at(1 - IndexOf(fd));
  unsigned in_the_way = InTheWay(type, bits, other);
  if (in_the_way == 0) return static_cast<LockType>(F_UNLCK);
  // Of several the kernel tells the first.
  unsigned first_one = in_the_way & (~in_the_way + 1);
  return static_cast<LockType>((other.write & first_one) != 0 ? F_WRLCK
                                                              : F_RDLCK);
}

}  // namespace co
