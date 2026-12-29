// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_H_
#define RINGWORK_SQLITE_H_

#include <cstddef>
#include <memory>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"
#include "ringwork/co.h"
#include "ringwork/mutex.h"
#include "ringwork/sqlite_vfs.h"
#include "ringwork/sqlite_waits.h"
#include "ringwork/stack.h"

namespace co {

// A connection to an SQLite database, for coroutines:
//
//   CO_ASSIGN_OR_RETURN(std::unique_ptr<SqliteConnection> database,
//                       co_await SqliteConnection::Open({.path = path}));
//   CO_RETURN_IF_ERROR(co_await database->Run([&](Connection &db) {
//     return db.Transaction([&] { ... }); }));
//
// While SQLite waits for the disk, or for another connection's lock, the thread
// goes on with other coroutines. All of SQLite works (ringwork/sqlite.md).
class SqliteConnection {
 public:
  using Connection = bedrock::sqlite3::Connection;

  // `factory`'s vfs_name stays empty: the connection has a VFS of its own.
  static Co<absl::StatusOr<absl_nonnull std::unique_ptr<SqliteConnection>>>
  Open(bedrock::sqlite3::ConnectionFactory factory);
  SqliteConnection(const SqliteConnection &) = delete;
  SqliteConnection &operator=(const SqliteConnection &) = delete;
  SqliteConnection(SqliteConnection &&) = delete;
  SqliteConnection &operator=(SqliteConnection &&) = delete;
  // No Run is under way. It gives memory back, and without a Close it blocks
  // for that.
  ~SqliteConnection();

  // Has `body` use the connection, and gives what it gives. A Run waits for
  // those before it, so a transaction ends in the Run that begins it.
  //
  // `body` is no coroutine. What it calls blocks the thread, but for SQLite. A
  // cancelled request's `body` never runs, or runs to its end.
  Co<absl::Status> Run(absl::FunctionRef<absl::Status(Connection &)> body);

  // Connection::Close.
  Co<absl::Status> Close();

 private:
  class Body;
  explicit SqliteConnection(absl_nonnull std::unique_ptr<Stack> stack);

  // Run, which nobody else may do meanwhile.
  Co<absl::Status> RunAlone(absl::FunctionRef<absl::Status(Connection &)> body);

  // Null in the destructor alone.
  absl_nullable std::unique_ptr<Stack> stack_;
  SqliteWaits waits_;
  Mutex mutex_;
  // Null until Open has made it.
  absl_nullable std::unique_ptr<SqliteVfs> vfs_;
  Connection connection_;
};

}  // namespace co

#endif  // RINGWORK_SQLITE_H_
