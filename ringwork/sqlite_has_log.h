// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_HAS_LOG_H_
#define RINGWORK_SQLITE_HAS_LOG_H_

#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"

namespace co {

// Whether the connection's own database has a write-ahead log. In a transaction
// that stays so to its end.
absl::StatusOr<bool> HasLog(bedrock::sqlite3::Connection &connection);

}  // namespace co

#endif  // RINGWORK_SQLITE_HAS_LOG_H_
