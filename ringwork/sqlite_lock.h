// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_LOCK_H_
#define RINGWORK_SQLITE_LOCK_H_

#include <sqlite3.h>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace co {

// One connection's lock on its database file, by the same bytes as SQLite's own
// (https://sqlite.org/lockingv3.html). The levels are SQLITE_LOCK_NONE to
// SQLITE_LOCK_EXCLUSIVE. After any error it has at least the locks of its
// level.
class SqliteLock {
 public:
  explicit SqliteLock(const bedrock::FileDescriptor &fd) : fd_(fd) {}

  // xLock: raises the level to `level`, which is never PENDING. Unavailable if
  // another connection is in the way; the level may be PENDING then, which
  // keeps new readers out.
  absl::Status Raise(int level);
  // xUnlock: lowers it to SHARED or NONE.
  absl::Status Lower(int level);
  int level() const { return level_; }

  // xCheckReservedLock: whether any connection, this one too, is at RESERVED or
  // above.
  absl::StatusOr<bool> AnyReserved() const;

 private:
  friend class SqliteLockProof;  // ringwork/proof/sqlite_lock_test.cc

  absl::Status Share();

  const bedrock::FileDescriptor &fd_;
  int level_ = SQLITE_LOCK_NONE;
};

}  // namespace co

#endif  // RINGWORK_SQLITE_LOCK_H_
