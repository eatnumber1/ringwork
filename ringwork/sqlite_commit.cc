// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_commit.h"

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "ringwork/sqlite_has_log.h"

namespace co {

using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::Durability;

namespace {

// Refuses a transaction inside of another one, whose end commits both.
absl::Status BeOutermost(Connection &connection) {
  if (!connection.InTransaction()) return absl::OkStatus();
  // It may be one whose rollback has failed: the next statement, whichever it
  // is, tries that again.
  RETURN_IF_ERROR(connection.Exec("SELECT 1"));
  if (!connection.InTransaction()) return absl::OkStatus();
  return bedrock::FailedPreconditionErrorBuilder()
         << "a transaction inside of another one is not committed at its end";
}

}  // namespace

absl::StatusOr<Committed> Committed::By(Connection &connection,
                                        SqliteBody body) {
  RETURN_IF_ERROR(BeOutermost(connection));
  RETURN_IF_ERROR(connection.Transaction([&] { return body(connection); }));
  return Committed();
}

absl::StatusOr<Synced> Synced::By(Connection &connection, SqliteBody body) {
  RETURN_IF_ERROR(BeOutermost(connection));
  RETURN_IF_ERROR(connection.Transaction(
      [&]() -> absl::Status {
        ASSIGN_OR_RETURN(bool has_log, HasLog(connection));
        if (has_log) return body(connection);
        return bedrock::FailedPreconditionErrorBuilder()
               << "only a database with a write-ahead log tells what is synced";
      },
      Durability::kSync));
  return Synced();
}

}  // namespace co
