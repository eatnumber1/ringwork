// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_commit.h"

#include <sqlite3.h>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "ringwork/sqlite_file.h"

namespace co {

using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::Durability;

namespace {

// How often the write-ahead log has been synced.
absl::StatusOr<sqlite3_int64> SyncsOfLog(const Connection &connection) {
  // The log, or else the rollback journal, which may be closed.
  sqlite3_file *log = nullptr;
  sqlite3_file_control(connection.Get(), "main", SQLITE_FCNTL_JOURNAL_POINTER,
                       static_cast<void *>(&log));
  sqlite3_int64 syncs = 0;
  if (log->pMethods == nullptr ||
      log->pMethods->xFileControl(log, SqliteFile::kSyncsOfLog, &syncs) !=
          SQLITE_OK) {
    return bedrock::FailedPreconditionErrorBuilder()
           << "only a database with a write-ahead log tells what is synced";
  }
  return syncs;
}

// Whether the write-ahead log is synced between two moments.
class LogWatch {
 public:
  // In a transaction, where the log is open.
  absl::Status Begin(const Connection &connection) {
    ASSIGN_OR_RETURN(before_, SyncsOfLog(connection));
    return absl::OkStatus();
  }
  // False too if it cannot tell.
  bool HasSynced(const Connection &connection) const {
    absl::StatusOr<sqlite3_int64> now = SyncsOfLog(connection);
    return now.ok() && *now != before_;
  }

 private:
  sqlite3_int64 before_ = 0;
};

}  // namespace

absl::StatusOr<Committed> Committed::By(Connection &connection,
                                        SqliteBody body) {
  RETURN_IF_ERROR(connection.Transaction([&] { return body(connection); }));
  return Committed();
}

absl::StatusOr<Synced> Synced::By(Connection &connection, SqliteBody body) {
  LogWatch log;
  RETURN_IF_ERROR(connection.Transaction(
      [&]() -> absl::Status {
        RETURN_IF_ERROR(log.Begin(connection));
        return body(connection);
      },
      Durability::kSync));
  // A COMMIT syncs nothing if the transaction has written nothing
  // (sqlite3PagerCommitPhaseOne, SQLite 3.53.4). One before it may have been
  // Durability::kNormal. Any sync within one is followed by its COMMIT's.
  if (!log.HasSynced(connection)) RETURN_IF_ERROR(connection.MakeDurable());
  return Synced();
}

}  // namespace co
