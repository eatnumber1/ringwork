// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_H_
#define RINGWORK_SQLITE_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"
#include "ringwork/co.h"
#include "ringwork/mutex.h"
#include "ringwork/sqlite_commit.h"
#include "ringwork/sqlite_vfs.h"
#include "ringwork/sqlite_waits.h"
#include "ringwork/stack.h"
#include "ringwork/status_macros.h"

namespace co {

class SqliteConnection;
class SqliteStatement;

// What the body of a SqliteConnection::Use calls. Each call that may wait is a
// coroutine: other coroutines of the thread may run at its co_await, and at no
// other place.
//
// One call at a time, and none while a Transaction of the same object is under
// way, whose body has an object of its own: such a call is FailedPrecondition.
// Nor is a SqliteStatement bound or read while a call is under way, though that
// is not refused.
class SqliteCalls {
 public:
  using Connection = bedrock::sqlite3::Connection;
  using Durability = bedrock::sqlite3::Durability;

  SqliteCalls(const SqliteCalls &) = delete;
  SqliteCalls &operator=(const SqliteCalls &) = delete;
  SqliteCalls(SqliteCalls &&) = delete;
  SqliteCalls &operator=(SqliteCalls &&) = delete;
  ~SqliteCalls() = default;

  // As those of Connection.
  Co<absl::Status> Exec(std::string_view sql);
  Co<absl::Status> ExecScript(std::string_view sql);
  // It is used before the next Prepared of the same SQL, and in this body.
  Co<absl::StatusOr<SqliteStatement>> Prepared(std::string_view sql);

  // Connection::Transaction around the coroutine `body(SqliteCalls &)`, which
  // gives an absl::Status and may wait for anything. When this gives OK its
  // changes are committed, and the Use goes on: what is to change along with
  // the database changes there, before another Use begins.
  template <typename Body>
  Co<absl::Status> Transaction(const Body &body,
                               Durability durability = Durability::kNormal) {
    co_return co_await Raw([&](Connection &connection) {
      return connection.Transaction([&] { return Inside(body); }, durability);
    });
  }
  // The same of Connection::ReadTransaction.
  template <typename Body>
  Co<absl::Status> ReadTransaction(const Body &body) {
    co_return co_await Raw([&](Connection &connection) {
      return connection.ReadTransaction([&] { return Inside(body); });
    });
  }

  // Gives what `call(Connection &)` gives, a status or a StatusOr: for what has
  // no method here, such as a backup. `call` is no coroutine, and the thread
  // goes on with others whenever SQLite waits in it. What else it calls blocks
  // the thread.
  template <typename Call>
  Co<std::invoke_result_t<const Call &, Connection &>> Raw(const Call &call) {
    if (busy_) co_return Busy();
    busy_ = true;
    // A Committed in it is not too old: it is made after the last wait of the
    // call, and the rest of the co_await goes straight on to here.
    // NOLINTNEXTLINE(bedrock-ends-at-pause): as said
    std::optional<std::invoke_result_t<const Call &, Connection &>> given;
    auto on_stack = [&] {
      waits_.Begin();
      given.emplace(call(connection_));
      waits_.End();
    };
    // A WhenAll or a Cancellable of the body can cancel it, and SQLite would
    // take a cancelled read for a broken disk.
    absl::Status ran = co_await Shielded(stack_.Run(on_stack));
    busy_ = false;
    CO_RETURN_IF_ERROR(ran);
    // The call has set it.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): as said
    co_return *std::move(given);
  }

 private:
  friend class SqliteConnection;
  SqliteCalls(Stack &stack, SqliteWaits &waits, Connection &connection)
      : stack_(stack), waits_(waits), connection_(connection) {}

  static absl::Status Busy();

  // From a transaction on the stack: what `body` gives.
  template <typename Body>
  absl::Status Inside(const Body &body) {
    SqliteCalls calls(stack_, waits_, connection_);
    return waits_.StepOut(body, calls);
  }

  Stack &stack_;
  SqliteWaits &waits_;
  Connection &connection_;
  bool busy_ = false;
};

// A statement of SqliteCalls::Prepared. What does not wait is as in
// bedrock::sqlite3::Statement.
class SqliteStatement {
 public:
  template <typename Value>
  absl::Status Bind(int index, const Value &value) {
    return statement_->Bind(index, value);
  }
  template <typename... Values>
  absl::Status BindAll(const Values &...values) {
    return statement_->BindAll(values...);
  }
  absl::Status BindSecret(int index, std::span<const uint8_t> value) {
    return statement_->BindSecret(index, value);
  }
  template <typename Value>
  Value Column(int index) {
    return statement_->Column<Value>(index);
  }
  template <typename Value>
  absl::StatusOr<Value> ColumnInRange(int index) {
    return statement_->ColumnInRange<Value>(index);
  }
  bool ColumnIsNull(int index) { return statement_->ColumnIsNull(index); }

  // Whether there is another row.
  Co<absl::StatusOr<bool>> Step();
  // For one that is left before its last row: it keeps what it reads, and a
  // checkpoint waits for that.
  Co<absl::Status> Reset();
  Co<absl::Status> ExecuteOnce();

 private:
  friend class SqliteCalls;
  SqliteStatement(SqliteCalls &calls, bedrock::sqlite3::Statement &statement)
      : calls_(&calls), statement_(&statement) {}

  SqliteCalls *absl_nonnull calls_;
  bedrock::sqlite3::Statement *absl_nonnull statement_;
};

// A connection to an SQLite database, for coroutines:
//
//   CO_RETURN_IF_ERROR(
//       co_await database->Use([&](SqliteCalls &db) -> Co<absl::Status> {
//         co_return co_await db.Exec("INSERT INTO t VALUES (1)");
//       }));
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
  // No Use is under way. It gives memory back, and without a Close it blocks
  // for that.
  ~SqliteConnection();

  // Has the coroutine `body(SqliteCalls &)` use the connection, and gives the
  // absl::Status that it gives. A Use waits for those before it. So one inside
  // another's body would wait forever.
  //
  // A cancelled request's `body` never runs, or runs to its end and does not
  // see the cancellation.
  template <typename Body>
  Co<absl::Status> Use(const Body &body) {
    CO_ASSIGN_OR_RETURN(Mutex::Held held, co_await mutex_.Lock());
    co_return co_await Shielded(UseAlone(body));
  }

  // A Use of one transaction, whose `body(Connection &)` is no coroutine. The
  // result says that it is committed, until the next co_await (sqlite.md has an
  // example). After an error nothing of it is there, but a crash may bring it
  // back if the disk failed.
  Co<absl::StatusOr<Committed>> Transaction(SqliteBody body);
  Co<absl::StatusOr<Synced>> SyncedTransaction(SqliteBody body);

  // Connection::Close, after the Uses before it. In a cancelled request it does
  // all of that too: what is not closed here blocks the thread in the
  // destructor. So a request must not call it from a Use of its own, which it
  // would wait for forever.
  Co<absl::Status> Close();

 private:
  explicit SqliteConnection(absl_nonnull std::unique_ptr<Stack> stack);

  // Use, which nobody else may do meanwhile.
  template <typename Body>
  Co<absl::Status> UseAlone(const Body &body) {
    SqliteCalls calls(*stack_, waits_, connection_);
    co_return co_await body(calls);
  }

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
