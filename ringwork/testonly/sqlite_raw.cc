// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/testonly/sqlite_raw.h"

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "bedrock/sqlite.h"
#include "ringwork/co.h"
#include "ringwork/sqlite.h"

namespace co {

Co<absl::Status> UseRaw(
    SqliteConnection &database,
    absl::FunctionRef<absl::Status(bedrock::sqlite3::Connection &)> call) {
  // It outlives its coroutine, which is awaited here.
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines): so
  co_return co_await database.Use([&](SqliteCalls &calls) -> Co<absl::Status> {
    co_return co_await calls.Raw(call);
  });
}

}  // namespace co
