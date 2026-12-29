// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_WAL_LOCKS_H_
#define RINGWORK_SQLITE_WAL_LOCKS_H_

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace co {

// One connection's locks on the index of a write-ahead log, by the same bytes
// as SQLite's own (https://sqlite.org/walformat.html, "WAL Locks").
class SqliteWalLocks {
 public:
  // SQLITE_OK or SQLite's code of an error, of which `status` may say more.
  struct Joined {
    int code;
    absl::Status status;
  };

  // `fd` is the index's, which has none of these locks yet.
  explicit SqliteWalLocks(const bedrock::FileDescriptor &fd) : fd_(fd) {}

  // Shares the lock of those that use the index. The first one of them has
  // `empty` empty it, as nobody knows what a crash of the machine has left of
  // it; if it may `only_read`, that is SQLITE_READONLY_CANTINIT. After another
  // error the file is to be closed, as a lock may be left.
  Joined Join(bool only_read, absl::FunctionRef<absl::Status()> empty);
  bool joined() const { return joined_; }

  // xShmLock, which gives SQLite's codes. After an error it has the locks that
  // it had.
  int Lock(int first, int count, int flags);

  // Whether another connection has a lock that a reader has.
  absl::StatusOr<bool> AnyReader() const;

  // The file is closed, and the locks are gone with it.
  void Forget();

 private:
  friend class SqliteWalLocksProof;  // ringwork/proof/sqlite_wal_locks_test.cc

  const bedrock::FileDescriptor &fd_;
  bool joined_ = false;
  // Which of the locks of xShmLock this connection has, a bit for each.
  unsigned held_ = 0;
};

}  // namespace co

#endif  // RINGWORK_SQLITE_WAL_LOCKS_H_
