// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What ringwork/sqlite_commit.cc calls of bedrock's Connection and of SQLite,
// for crux-llvm, by what bedrock/sqlite.h and SQLite 3.53.4 promise: a COMMIT
// with Durability::kSync syncs the log, and with it each commit before, if the
// transaction has written anything; else it syncs nothing. That SQLite does so
// is not proved here. ringwork/sqlite_test.cc looks at it.
#include <sqlite3.h>

#include <cerrno>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "ringwork/proof/commit_steps.h"
#include "ringwork/sqlite_file.h"

namespace co {
namespace {

using ::bedrock::Check;
using ::bedrock::Either;
using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::Durability;

sqlite3_int64 g_syncs = 0;

absl::Status Failure() {
  g_commit_steps.failed = true;
  return bedrock::ErrnoToStatus(EIO, "SQLite");
}

int ControlLog(sqlite3_file *absl_nonnull /*file*/, int operation,
               void *absl_nullable argument) {
  Check(operation == SqliteFile::kSyncsOfLog, "only the syncs are asked for");
  if (!g_commit_steps.has_log) return SQLITE_NOTFOUND;
  *static_cast<sqlite3_int64 *>(argument) = g_syncs;
  return SQLITE_OK;
}
sqlite3_io_methods g_methods = {};
sqlite3_file g_file;

}  // namespace

// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves these names.
int FileControl(sqlite3 *absl_nullable database, const void *absl_nonnull name,
                int operation,
                void *absl_nonnull argument) __asm__("sqlite3_file_control");
int FileControl(sqlite3 *absl_nullable /*database*/,
                const void *absl_nonnull /*name*/, int operation,
                void *absl_nonnull argument) {
  Check(operation == SQLITE_FCNTL_JOURNAL_POINTER, "the log is asked for");
  g_methods.xFileControl = ControlLog;
  g_file.pMethods = &g_methods;
  *static_cast<sqlite3_file **>(argument) = &g_file;
  return SQLITE_OK;
}

sqlite3 *absl_nullable GetOf(const Connection *absl_nonnull connection) __asm__(
    "_ZNK7bedrock7sqlite310Connection3GetEv");
sqlite3 *absl_nullable GetOf(const Connection *absl_nonnull /*connection*/) {
  return nullptr;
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
  g_commit_steps.committed = true;
  if (!g_commit_steps.wrote) return absl::OkStatus();
  g_commit_steps.all_synced = durability == Durability::kSync;
  if (g_commit_steps.all_synced) ++g_syncs;
  return absl::OkStatus();
}

absl::Status MakeDurable(Connection *absl_nonnull connection) __asm__(
    "_ZN7bedrock7sqlite310Connection11MakeDurableEv");
absl::Status MakeDurable(Connection *absl_nonnull /*connection*/) {
  g_commit_steps.made_durable = true;
  if (Either("the sync fails")) return Failure();
  g_commit_steps.all_synced = true;
  return absl::OkStatus();
}
// NOLINTEND(misc-use-internal-linkage)

}  // namespace co
