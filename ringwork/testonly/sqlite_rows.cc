// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/testonly/sqlite_rows.h"

#include <sqlite3.h>

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/sqlite.h"

namespace co {

using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::Statement;

absl::StatusOr<std::vector<std::string>> Rows(Connection &database,
                                              std::string_view sql) {
  std::vector<std::string> rows;
  ASSIGN_OR_RETURN(Statement * statement, database.Prepared(sql));
  RETURN_IF_ERROR(statement->ForEachRow([&](Statement &row) {
    std::string text;
    for (int i = 0; i < sqlite3_column_count(row.Get()); ++i) {
      absl::StrAppend(&text, i == 0 ? "" : "|", row.Column<std::string>(i));
    }
    rows.push_back(text);
    return absl::OkStatus();
  }));
  return rows;
}

}  // namespace co
