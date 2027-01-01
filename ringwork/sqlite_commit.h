// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What tells that a transaction is committed: a function that notes in memory
// what the database now says asks its caller for a `const co::Committed &`, or
// for a `const co::Synced &` if it claims that something is on the disk.
//
// Only a commit makes one (the Transaction of SqliteConnection and that of
// BlockingSqliteConnection), and it says so of that moment alone: at the next
// co_await others may change the database. So it is a local variable that ends
// before that, which a lint sees to (bedrock-ends-at-pause). It has no copy and
// no assignment, and `new` refuses it. A move is there for absl::StatusOr.
#ifndef RINGWORK_SQLITE_COMMIT_H_
#define RINGWORK_SQLITE_COMMIT_H_

#include <cstddef>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/caller_locks_ref.h"
#include "bedrock/sqlite.h"

namespace co {

// What a transaction does: no coroutine, so nobody else uses the connection
// meanwhile. But others run whenever SQLite waits in it. It runs before the
// transaction's co_await ends, and so under its caller's locks.
using SqliteBody =
    bedrock::CallerLocksRef<absl::Status(bedrock::sqlite3::Connection &)>;

// A transaction is committed. A crash of the machine may still undo it.
class [[clang::annotate("bedrock::ends_at_pause")]] Committed {
 public:
  // Written out, as std::bit_cast would make one of a class whose moves are
  // trivial.
  Committed(Committed && /*other*/) noexcept {}
  Committed &operator=(Committed &&) = delete;
  Committed(const Committed &) = delete;
  Committed &operator=(const Committed &) = delete;
  ~Committed() = default;
  static void *absl_nonnull operator new(size_t) = delete;
  static void *absl_nonnull operator new[](size_t) = delete;
  // absl::StatusOr's.
  static void *absl_nonnull operator new(size_t /*size*/,
                                         void *absl_nonnull place) noexcept {
    return place;
  }

 private:
  friend class BlockingSqliteConnection;
  friend class CommitProof;  // ringwork/proof/sqlite_commit_test.cc
  friend class SqliteConnection;
  friend class Synced;
  Committed() = default;

  // Connection::Transaction. FailedPrecondition if `connection` is in one.
  static absl::StatusOr<Committed> By(bedrock::sqlite3::Connection &connection,
                                      SqliteBody body);
};

// A transaction is committed, and it is on the disk with all that were
// committed before it, by any connection: those of the connection's own
// database, not of an attached one.
class [[clang::annotate("bedrock::ends_at_pause")]] Synced final
    : public Committed {
 private:
  friend class BlockingSqliteConnection;
  friend class CommitProof;
  friend class SqliteConnection;
  Synced() = default;

  // The same with Durability::kSync. Without a write-ahead log it is
  // FailedPrecondition, and `body` does not run.
  static absl::StatusOr<Synced> By(bedrock::sqlite3::Connection &connection,
                                   SqliteBody body);
};

}  // namespace co

#endif  // RINGWORK_SQLITE_COMMIT_H_
