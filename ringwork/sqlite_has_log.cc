// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_has_log.h"

#include <string>

#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"

namespace co {

using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::Statement;

absl::StatusOr<bool> HasLog(Connection &connection) {
  // Not of the connection's cache: a statement that is left at its row would
  // keep the transaction from its COMMIT.
  ASSIGN_OR_RETURN(Statement mode,
                   Statement::Prepare(connection, "PRAGMA main.journal_mode"));
  // It always has a row.
  RETURN_IF_ERROR(mode.Step().status());
  return mode.Column<std::string>(0) == "wal";
}

}  // namespace co
