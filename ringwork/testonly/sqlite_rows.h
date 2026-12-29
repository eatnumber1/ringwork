// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_TESTONLY_SQLITE_ROWS_H_
#define RINGWORK_TESTONLY_SQLITE_ROWS_H_

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include "bedrock/sqlite.h"

namespace co {

// Runs one statement, and gives its rows as text: "first column|second".
absl::StatusOr<std::vector<std::string>> Rows(
    bedrock::sqlite3::Connection &database, std::string_view sql);

}  // namespace co

#endif  // RINGWORK_TESTONLY_SQLITE_ROWS_H_
