// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the proof of SqliteLock shares with its stand-in for the kernel
// (proof_only/sqlite_byte_locks_stub.cc).
#ifndef RINGWORK_PROOF_SQLITE_LOCK_STEPS_H_
#define RINGWORK_PROOF_SQLITE_LOCK_STEPS_H_

#include <array>

#include "absl/base/nullability.h"
#include "bedrock/fd.h"
#include "ringwork/sqlite_byte_locks.h"

namespace co {

// What one open file has locked of the bytes of a database: F_UNLCK, F_RDLCK or
// F_WRLCK for each part.
struct SqliteLocks {
  LockType pending;
  LockType reserved;
  LockType shared;
  bool operator==(const SqliteLocks &) const = default;
};

struct SqliteLockKernel {
  // Null with the kernel itself.
  std::array<const bedrock::FileDescriptor *absl_nullable, 2> files;
  std::array<SqliteLocks, 2> locks;
  // Whether a call may fail for another reason than a lock in the way, and
  // whether one has.
  bool may_fail;
  bool failed;
};
inline SqliteLockKernel g_sqlite_lock_kernel = {};

}  // namespace co

#endif  // RINGWORK_PROOF_SQLITE_LOCK_STEPS_H_
