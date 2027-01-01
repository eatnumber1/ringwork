// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/blocking_sqlite.h"

#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "ringwork/co.h"
#include "ringwork/sqlite_commit.h"

namespace co {
namespace {

constexpr char kWhy[] = "who takes this class asks for it";

}  // namespace

Co<absl::StatusOr<Committed>> BlockingSqliteConnection::Transaction(
    SqliteBody body) {
  co_return bedrock::BlockOnPurpose(
      kWhy, [&] { return Committed::By(connection_, body); });
}

Co<absl::StatusOr<Synced>> BlockingSqliteConnection::SyncedTransaction(
    SqliteBody body) {
  co_return bedrock::BlockOnPurpose(
      kWhy, [&] { return Synced::By(connection_, body); });
}

}  // namespace co
