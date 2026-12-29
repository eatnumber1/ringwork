// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_waits.h"

#include <sqlite3.h>

#include <atomic>
#include <optional>
#include <string>
#include <string_view>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "bedrock/blocking.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace co {
namespace {

Co<absl::Status> Block(absl::FunctionRef<void()> call) {
  co_return (co_await Blocking([&] {
    call();
    return 0;
  })).status();
}

}  // namespace

std::optional<int> SqliteWaits::CallingIo::Submit(Operation &operation) {
  return bedrock::BlockOnPurpose("a call outside of a Run is to block",
                                 [&] { return operation.Call(); });
}

void SqliteWaits::CallingIo::Cancel(Operation & /*operation*/) {}

Inbox &SqliteWaits::CallingIo::inbox() { return inbox_.emplace(nullptr); }

bool SqliteWaits::HoldsDirectoryMutex() {
  // SQLITE_MUTEX_STATIC_TEMPDIR in sqliteInt.h of SQLite 3.53.4.
  sqlite3_mutex *mutex = sqlite3_mutex_alloc(SQLITE_MUTEX_STATIC_VFS1);
  if (sqlite3_mutex_try(mutex) != SQLITE_OK) return true;
  sqlite3_mutex_leave(mutex);
  return false;
}

void SqliteWaits::MakeElsewhere(absl::FunctionRef<void()> call) {
  // Only a cancellation keeps a call from being made, and a Run is shielded
  // from that.
  bool made = Do(Block, call).ok();
  if (!made) __builtin_trap();
}

int SqliteWaits::Failed(int code, const absl::Status &status,
                        std::string_view path) {
  last_errno_.store(bedrock::StatusToErrno(status), std::memory_order_relaxed);
  sqlite3_log(code, "%s", absl::StrCat(path, ": ", status).c_str());
  return code;
}

}  // namespace co
