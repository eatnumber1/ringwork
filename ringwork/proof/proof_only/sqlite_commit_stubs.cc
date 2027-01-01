// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What ringwork/sqlite_commit.cc calls of bedrock's Connection, for crux-llvm,
// by what bedrock/sqlite.h promises: a transaction with Durability::kSync has
// synced the log when it gives OK, and with it each commit before, also if it
// wrote nothing; without a log it says nothing of that. Any statement tries a
// rollback that has failed again. That all this is so is not proved here:
// ringwork/sqlite_test.cc looks at it.
#include <cerrno>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "ringwork/proof/commit_steps.h"
#include "ringwork/sqlite_has_log.h"

namespace co {
namespace {

using ::bedrock::Check;
using ::bedrock::Either;
using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::Durability;

absl::Status Failure() {
  g_commit_steps.failed = true;
  return bedrock::ErrnoToStatus(EIO, "SQLite");
}

}  // namespace

absl::StatusOr<bool> HasLog(Connection & /*connection*/) {
  Check(g_commit_steps.in_transaction, "asked while it stays so");
  if (Either("the PRAGMA fails")) return Failure();
  return g_commit_steps.has_log;
}

// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves these names.
bool InTransaction(const Connection *absl_nonnull connection) __asm__(
    "_ZNK7bedrock7sqlite310Connection13InTransactionEv");
bool InTransaction(const Connection *absl_nonnull /*connection*/) {
  return g_commit_steps.is_nested || g_commit_steps.is_left_over;
}

absl::Status
Execute(Connection *absl_nonnull connection, std::string_view sql) __asm__(
    "_ZN7bedrock7sqlite310Connection4ExecENSt3__"
    "117basic_string_viewIcNS2_11char_traitsIcEE"
    "EE");
absl::Status Execute(Connection *absl_nonnull /*connection*/,
                     std::string_view /*sql*/) {
  if (!g_commit_steps.is_left_over) return absl::OkStatus();
  if (Either("the rollback fails again")) return Failure();
  g_commit_steps.is_left_over = false;
  return absl::OkStatus();
}

absl::Status
Transact(Connection *absl_nonnull connection, absl::FunctionRef<absl::Status()> body, Durability durability) __asm__(
    "_ZN7bedrock7sqlite310Connection11Transactio"
    "nEN4absl12lts_2026081711FunctionRefIFNS3_6S"
    "tatusEvEEENS0_10DurabilityE");
absl::Status Transact(Connection *absl_nonnull /*connection*/,
                      absl::FunctionRef<absl::Status()> body,
                      Durability durability) {
  if (Either("BEGIN fails")) return Failure();
  g_commit_steps.in_transaction = true;
  absl::Status status = body();
  g_commit_steps.in_transaction = false;
  if (!status.ok()) return status;
  g_commit_steps.wrote = Either("it has written");
  if (Either("COMMIT fails")) return Failure();
  // Inside of another one it is a savepoint.
  g_commit_steps.committed = !g_commit_steps.is_nested;
  if (durability == Durability::kNormal) {
    if (g_commit_steps.wrote) g_commit_steps.all_synced = false;
    return absl::OkStatus();
  }
  if (!g_commit_steps.wrote && Either("the sync fails")) return Failure();
  if (g_commit_steps.has_log) g_commit_steps.all_synced = true;
  return absl::OkStatus();
}
// NOLINTEND(misc-use-internal-linkage)

}  // namespace co
