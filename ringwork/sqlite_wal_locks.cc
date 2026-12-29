// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_wal_locks.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/types.h>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "ringwork/sqlite_byte_locks.h"

namespace co {
namespace {

// Where the locks are in the file, which are part of its format: first the
// eight of xShmLock, and then the one that whoever uses the file shares.
constexpr off_t kLocks = 120;
// WAL_READ_LOCK(0) in wal.c of SQLite 3.53.4.
constexpr off_t kFirstReader = kLocks + 3;
constexpr off_t kReaders = SQLITE_SHM_NLOCK - 3;  // WAL_NREADER there
constexpr off_t kUse = kLocks + SQLITE_SHM_NLOCK;

int CodeOf(const absl::Status &status) {
  if (status.ok()) return SQLITE_OK;
  return IsBusy(status) ? SQLITE_BUSY : SQLITE_IOERR_SHMLOCK;
}

}  // namespace

SqliteWalLocks::Joined SqliteWalLocks::Join(
    bool only_read, absl::FunctionRef<absl::Status()> empty) {
  absl::StatusOr<LockType> other = LockInTheWay(fd_, F_WRLCK, kUse, 1);
  if (!other.ok()) return {.code = SQLITE_IOERR_LOCK, .status = other.status()};
  // Another one is emptying it.
  if (*other == F_WRLCK) return {.code = SQLITE_BUSY, .status = {}};
  if (*other == F_UNLCK) {
    if (only_read) return {.code = SQLITE_READONLY_CANTINIT, .status = {}};
    absl::Status alone = LockBytes(fd_, F_WRLCK, kUse, 1);
    if (!alone.ok()) return {.code = CodeOf(alone), .status = {}};
    absl::Status emptied = empty();
    if (!emptied.ok()) return {.code = SQLITE_IOERR_SHMOPEN, .status = emptied};
  }
  absl::Status shared = LockBytes(fd_, F_RDLCK, kUse, 1);
  joined_ = shared.ok();
  return {.code = CodeOf(shared), .status = {}};
}

int SqliteWalLocks::Lock(int first, int count, int flags) {
  unsigned mask = ((1U << static_cast<unsigned>(count)) - 1)
                  << static_cast<unsigned>(first);
  bool unlock = (flags & SQLITE_SHM_UNLOCK) != 0;
  // SQLite also gives up what it does not have.
  if (unlock && (held_ & mask) == 0) return SQLITE_OK;
  LockType type = F_UNLCK;
  if (!unlock) type = (flags & SQLITE_SHM_SHARED) != 0 ? F_RDLCK : F_WRLCK;
  absl::Status locked = LockBytes(fd_, type, kLocks + first, count);
  if (!locked.ok()) return CodeOf(locked);
  held_ = unlock ? held_ & ~mask : held_ | mask;
  return SQLITE_OK;
}

absl::StatusOr<bool> SqliteWalLocks::AnyReader() const {
  ASSIGN_OR_RETURN(LockType other,
                   LockInTheWay(fd_, F_WRLCK, kFirstReader, kReaders));
  return other != F_UNLCK;
}

void SqliteWalLocks::Forget() {
  joined_ = false;
  held_ = 0;
}

}  // namespace co
