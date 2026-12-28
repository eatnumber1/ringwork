// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite.h"

#include <sqlite3.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#if __has_feature(realtime_sanitizer)
#include "bedrock/blocking.h"
#endif
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "ringwork/read_in_memory.h"

namespace co {
namespace {

// pread(2), as SQLite calls it.
ssize_t Pread(int file, void *absl_nonnull data, size_t size, off_t offset) {
  absl::StatusOr<size_t> got = ReadIfInMemory(
      file, bedrock::SpanOf(static_cast<std::byte *>(data), size), offset);
  if (got.ok()) return static_cast<ssize_t>(*got);
  errno = bedrock::StatusToErrno(got.status());
  return -1;
}

#if __has_feature(realtime_sanitizer)
// Lets a coroutine lock SQLite's own mutexes: it holds one for a short work on
// its tables, as malloc does its lock.
void AllowMutexes() {
  static const sqlite3_mutex_methods own = [] {
    sqlite3_mutex_methods methods = {};
    // It has its methods from its first start on, and tells and takes them only
    // while it is stopped.
    sqlite3_initialize();
    sqlite3_shutdown();
    sqlite3_config(SQLITE_CONFIG_GETMUTEX, &methods);
    sqlite3_mutex_methods allowed = methods;
    allowed.xMutexEnter = [](sqlite3_mutex *absl_nonnull mutex) {
      bedrock::BlockOnPurpose("another thread's short work in SQLite",
                              [&] { own.xMutexEnter(mutex); });
    };
    allowed.xMutexLeave = [](sqlite3_mutex *absl_nonnull mutex) {
      bedrock::BlockOnPurpose("it wakes those that wait for the mutex",
                              [&] { own.xMutexLeave(mutex); });
    };
    sqlite3_config(SQLITE_CONFIG_MUTEX, &allowed);
    return methods;
  }();
}
#endif

}  // namespace

absl::Status PrepareSqlite() {
#if __has_feature(realtime_sanitizer)
  AllowMutexes();
#endif
  sqlite3_vfs *const vfs = sqlite3_vfs_find("unix");
  // The version that has xSetSystemCall (sqlite.org/c3ref/vfs.html).
  constexpr int kSystemCalls = 3;
  // Without a pread it reads by pread64 or by read, and would take ours unused.
  if (vfs == nullptr || vfs->iVersion < kSystemCalls ||
      vfs->xGetSystemCall(vfs, "pread") == nullptr ||
      vfs->xSetSystemCall(vfs, "pread",
                          reinterpret_cast<sqlite3_syscall_ptr>(&Pread)) !=
          SQLITE_OK) {
    return bedrock::InternalErrorBuilder()
           << "SQLite has no unix VFS whose pread can be set";
  }
  return absl::OkStatus();
}

}  // namespace co
