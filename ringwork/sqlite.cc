// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite.h"

#include <sqlite3.h>
#include <sys/types.h>

#include <cstddef>
#include <memory>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/mutex.h"
#include "ringwork/sqlite_open.h"
#include "ringwork/sqlite_vfs.h"
#include "ringwork/stack.h"
#include "ringwork/status_macros.h"

namespace co {
namespace {

// As much as a thread has. Only what is used takes memory: some 10 KB for what
// is usual, and more for an expression or a schema that is nested deeply.
constexpr size_t kStackBytes = size_t{8} << 20;

}  // namespace

// Calls the body of a Run, and keeps what it gives.
class SqliteConnection::Body {
 public:
  Body(SqliteConnection &self,
       absl::FunctionRef<absl::Status(Connection &)> body)
      : self_(self), body_(body) {}
  void operator()() {
    self_.waits_.Begin();
    status_ = body_(self_.connection_);
    self_.waits_.End();
  }
  const absl::Status &status() const { return status_; }

 private:
  SqliteConnection &self_;
  absl::FunctionRef<absl::Status(Connection &)> body_;
  absl::Status status_ = absl::OkStatus();
};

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
      co_await made->Run([&](Connection &connection) -> absl::Status {
        ASSIGN_OR_RETURN(connection, factory.Open());
        return absl::OkStatus();
      }));
  co_return made;
}

Co<absl::Status> SqliteConnection::Run(
    absl::FunctionRef<absl::Status(Connection &)> body) {
  CO_ASSIGN_OR_RETURN(Mutex::Held held, co_await mutex_.Lock());
  // SQLite would take a cancelled read for a broken disk.
  co_return co_await Shielded(RunAlone(body));
}

Co<absl::Status> SqliteConnection::RunAlone(
    absl::FunctionRef<absl::Status(Connection &)> body) {
  Body call(*this, body);
  CO_RETURN_IF_ERROR(co_await stack_->Run(call));
  co_return call.status();
}

Co<absl::Status> SqliteConnection::Close() {
  co_return co_await Run(
      [](Connection &connection) { return connection.Close(); });
}

}  // namespace co
