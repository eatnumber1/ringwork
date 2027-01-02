// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite.h"

#include <sqlite3.h>
#include <sys/types.h>

#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/mutex.h"
#include "ringwork/sqlite_commit.h"
#include "ringwork/sqlite_open.h"
#include "ringwork/sqlite_vfs.h"
#include "ringwork/sqlite_waits.h"
#include "ringwork/stack.h"
#include "ringwork/status_macros.h"

namespace co {

using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::Statement;

namespace {

// As much as a thread has. Only what is used takes memory: some 10 KB for what
// is usual, and more for an expression or a schema that is nested deeply.
constexpr size_t kStackBytes = size_t{8} << 20;

}  // namespace

absl::Status SqliteCalls::Busy() {
  return bedrock::FailedPreconditionErrorBuilder()
         << "a SqliteCalls has one call at a time, and in a transaction those "
            "of its body's own";
}

Co<absl::Status> SqliteCalls::Exec(std::string_view sql) {
  co_return co_await Raw(
      [&](Connection &connection) { return connection.Exec(sql); });
}

Co<absl::Status> SqliteCalls::ExecScript(std::string_view sql) {
  co_return co_await Raw(
      [&](Connection &connection) { return connection.ExecScript(sql); });
}

Co<absl::StatusOr<SqliteStatement>> SqliteCalls::Prepared(
    std::string_view sql) {
  CO_ASSIGN_OR_RETURN(Statement * statement,
                      co_await Raw([&](Connection &connection) {
                        return connection.Prepared(sql);
                      }));
  co_return SqliteStatement(*this, *statement);
}

Co<absl::StatusOr<bool>> SqliteStatement::Step() {
  co_return co_await calls_->Raw(
      [&](Connection &) { return statement_->Step(); });
}

Co<absl::Status> SqliteStatement::Reset() {
  co_return co_await calls_->Raw(
      [&](Connection &) { return statement_->Reset(); });
}

Co<absl::Status> SqliteStatement::ExecuteOnce() {
  co_return co_await calls_->Raw(
      [&](Connection &) { return statement_->ExecuteOnce(); });
}

SqliteConnection::SqliteConnection(absl_nonnull std::unique_ptr<Stack> stack)
    : stack_(std::move(stack)), waits_(*stack_) {}

SqliteConnection::~SqliteConnection() {
  bedrock::BlockOnPurpose("munmap, and what Close has left", [&] {
    // The latter ones are used by those before them.
    connection_ = Connection();
    vfs_.reset();
    stack_.reset();
  });
}

Co<absl::StatusOr<absl_nonnull std::unique_ptr<SqliteConnection>>>
SqliteConnection::Open(bedrock::sqlite3::ConnectionFactory factory) {
  if (!factory.vfs_name.empty()) {
    co_return bedrock::InvalidArgumentErrorBuilder()
        << "a co::SqliteConnection has a VFS of its own";
  }
  std::unique_ptr<SqliteConnection> made;
  absl::Status prepared =
      bedrock::BlockOnPurpose("memory and /proc", [&]() -> absl::Status {
        ASSIGN_OR_RETURN(std::unique_ptr<Stack> stack,
                         Stack::Make(kStackBytes));
        made.reset(new SqliteConnection(std::move(stack)));
        // Before the call goes to another thread, which has another one.
        ASSIGN_OR_RETURN(mode_t umask, OwnUmask());
        RETURN_IF_ERROR(TakeStandardStreams());
        ASSIGN_OR_RETURN(made->vfs_, SqliteVfs::Make(made->waits_, umask));
        return absl::OkStatus();
      });
  CO_RETURN_IF_ERROR(prepared);
  factory.vfs_name = made->vfs_->name();
  // Two connections of a shared cache would take one mutex on one thread, each
  // while the other waits.
  factory.flags &= ~SQLITE_OPEN_SHAREDCACHE;
  factory.flags |= SQLITE_OPEN_PRIVATECACHE;
  CO_RETURN_IF_ERROR(
      // It outlives its coroutine, which is awaited here.
      // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines): so
      co_await made->Use([&](SqliteCalls &calls) -> Co<absl::Status> {
        co_return co_await calls.Raw(
            [&](Connection &connection) -> absl::Status {
              ASSIGN_OR_RETURN(connection, factory.Open());
              return absl::OkStatus();
            });
      }));
  co_return made;
}

Co<absl::StatusOr<Committed>> SqliteConnection::Transaction(SqliteBody body) {
  CO_ASSIGN_OR_RETURN(Mutex::Held held, co_await mutex_.Lock());
  SqliteCalls calls(*stack_, waits_, connection_);
  co_return co_await calls.Raw(
      [&](Connection &connection) { return Committed::By(connection, body); });
}

Co<absl::StatusOr<Synced>> SqliteConnection::SyncedTransaction(
    SqliteBody body) {
  CO_ASSIGN_OR_RETURN(Mutex::Held held, co_await mutex_.Lock());
  SqliteCalls calls(*stack_, waits_, connection_);
  co_return co_await calls.Raw(
      [&](Connection &connection) { return Synced::By(connection, body); });
}

Co<absl::Status> SqliteConnection::Close() {
  auto close = [](SqliteCalls &calls) -> Co<absl::Status> {
    co_return co_await calls.Raw(
        [](Connection &connection) { return connection.Close(); });
  };
  co_return co_await Shielded(Use(close));
}

}  // namespace co
