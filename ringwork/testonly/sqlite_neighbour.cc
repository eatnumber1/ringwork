// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Runs SQL on a database as any program does, with SQLite's own files, for a
// test of what it and ringwork's connections do to each other:
//
//   sqlite_neighbour DATABASE STEP...
//
// A step is SQL, whose answer is a line, or `wait:PATH`: it waits until
// somebody has opened the FIFO at PATH and closed it.
#include <fcntl.h>
#include <sqlite3.h>

#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/log/check.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/subprocess.h"
#include "bedrock/syscalls.h"

namespace {

// The first column of the first row, or how it failed.
std::string Answer(sqlite3 &database, std::string_view sql) {
  sqlite3_stmt *statement = nullptr;
  sqlite3_prepare_v2(&database, sql.data(), static_cast<int>(sql.size()),
                     &statement, nullptr);
  std::string answer = "done";
  int code = sqlite3_step(statement);
  if (code == SQLITE_ROW) {
    answer = absl::NullSafeStringView(
        reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)));
  } else if (code != SQLITE_DONE) {
    answer = sqlite3_errmsg(&database);
  }
  sqlite3_finalize(statement);
  return answer;
}

}  // namespace

int main(int argc, char *absl_nonnull *absl_nonnull argv) {
  std::span<char *absl_nonnull> arguments =
      bedrock::SpanOf(argv, static_cast<size_t>(argc));
  CHECK_GE(arguments.size(), size_t{2});
  sqlite3 *absl_nullable database = nullptr;
  CHECK_EQ(sqlite3_open(arguments[1], &database), SQLITE_OK);
  // So that each answer is written at once.
  CHECK_EQ(std::setvbuf(stdout, nullptr, _IOLBF, BUFSIZ), 0);
  for (std::string_view step : arguments.subspan(2)) {
    if (absl::ConsumePrefix(&step, "wait:")) {
      absl::StatusOr<bedrock::FileDescriptor> fifo =
          bedrock::syscalls::open(step, O_RDONLY);
      CHECK_OK(fifo);
      CHECK_OK(bedrock::ReadAll(*fifo));
      continue;
    }
    absl::PrintF("%s\n", Answer(*database, step));
  }
  CHECK_EQ(sqlite3_close(database), SQLITE_OK);
  return 0;
}
