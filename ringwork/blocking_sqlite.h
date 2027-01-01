// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_BLOCKING_SQLITE_H_
#define RINGWORK_BLOCKING_SQLITE_H_

#include "absl/base/attributes.h"
#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"
#include "ringwork/co.h"
#include "ringwork/sqlite_commit.h"

namespace co {

// Transactions as those of SqliteConnection, on a connection with any VFS: each
// blocks the thread until it has ended, its sync too. For a database whose
// transactions are shorter than a change of stacks is worth, and for code that
// is to have either kind.
//
// With a connection of a bedrock::sqlite3::OneProgramDatabase no other program
// makes it wait.
//
// Nothing else runs on the thread meanwhile. So it has no lock: one thread
// uses the connection, or the caller has a lock for it.
class BlockingSqliteConnection {
 public:
  explicit BlockingSqliteConnection(
      bedrock::sqlite3::Connection &connection ABSL_ATTRIBUTE_LIFETIME_BOUND)
      : connection_(connection) {}

  // As those of SqliteConnection. FailedPrecondition in another transaction of
  // the connection, whose end is the one that commits.
  Co<absl::StatusOr<Committed>> Transaction(SqliteBody body);
  Co<absl::StatusOr<Synced>> SyncedTransaction(SqliteBody body);

 private:
  bedrock::sqlite3::Connection &connection_;
};

}  // namespace co

#endif  // RINGWORK_BLOCKING_SQLITE_H_
