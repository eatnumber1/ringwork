// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the proof of SqliteWalLocks shares with its stand-in for the kernel
// (proof_only/sqlite_wal_byte_locks_stub.cc).
#ifndef RINGWORK_PROOF_SQLITE_WAL_LOCK_STEPS_H_
#define RINGWORK_PROOF_SQLITE_WAL_LOCK_STEPS_H_

#include <sqlite3.h>

#include <array>
#include <cstddef>

#include "absl/base/nullability.h"
#include "bedrock/fd.h"

namespace co {

// The bytes that one open file has locked of an index: a bit for each of the
// nine, the last of which says that the file is in use.
struct WalLocks {
  unsigned read;
  unsigned write;
  bool operator==(const WalLocks &) const = default;
};
// The eight that xShmLock locks (SQLITE_SHM_NLOCK) and that one.
inline constexpr int kWalLocks = SQLITE_SHM_NLOCK + 1;
// The bit of the last one.
inline constexpr unsigned kInUse = 1U << static_cast<unsigned>(kWalLocks - 1);

struct SqliteWalKernel {
  // Null with the kernel itself.
  std::array<const bedrock::FileDescriptor *absl_nullable, 2> files;
  std::array<WalLocks, 2> locks;
  // Whether the index is what a crash of the machine has left.
  bool stale;
  // Whether the other one goes on between two calls.
  bool other_moves;
  // Whether a call may fail for another reason than a lock in the way, and
  // whether one has.
  bool may_fail;
  bool failed;
};
inline SqliteWalKernel g_sqlite_wal_kernel = {};

}  // namespace co

#endif  // RINGWORK_PROOF_SQLITE_WAL_LOCK_STEPS_H_
