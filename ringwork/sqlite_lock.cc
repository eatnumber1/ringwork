// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_lock.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/types.h>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "ringwork/sqlite_byte_locks.h"

namespace co {
namespace {

// The bytes that connections lock, in os.h of SQLite 3.53.4. They are part of
// the file format, and hold no data.
constexpr off_t kPending = 0x40000000;
constexpr off_t kReserved = kPending + 1;
constexpr off_t kShared = kPending + 2;
constexpr off_t kSharedCount = 510;  // SHARED_SIZE in os.h

}  // namespace

absl::Status SqliteLock::Raise(int level) {
  if (level_ >= level) return absl::OkStatus();
  if (level == SQLITE_LOCK_SHARED) return Share();
  if (level == SQLITE_LOCK_RESERVED) {
    RETURN_IF_ERROR(LockBytes(fd_, F_WRLCK, kReserved, 1));
    level_ = level;
    return absl::OkStatus();
  }
  // From SHARED, to roll back the journal that a crash left, it goes without
  // PENDING, as SQLite's own does.
  if (level_ == SQLITE_LOCK_RESERVED) {
    RETURN_IF_ERROR(LockBytes(fd_, F_WRLCK, kPending, 1));
    level_ = SQLITE_LOCK_PENDING;
  }
  RETURN_IF_ERROR(LockBytes(fd_, F_WRLCK, kShared, kSharedCount));
  level_ = level;
  return absl::OkStatus();
}

// The pending byte is held meanwhile, so nobody gets in past a writer that
// waits for the readers to go.
absl::Status SqliteLock::Share() {
  RETURN_IF_ERROR(LockBytes(fd_, F_RDLCK, kPending, 1));
  absl::Status shared = LockBytes(fd_, F_RDLCK, kShared, kSharedCount);
  shared.Update(LockBytes(fd_, F_UNLCK, kPending, 1));
  if (shared.ok()) level_ = SQLITE_LOCK_SHARED;
  return shared;
}

absl::Status SqliteLock::Lower(int level) {
  if (level_ <= level) return absl::OkStatus();
  if (level == SQLITE_LOCK_NONE) {
    // SQLite takes the lock for gone also if this fails.
    level_ = level;
    return LockBytes(fd_, F_UNLCK, 0, 0);
  }
  RETURN_IF_ERROR(LockBytes(fd_, F_RDLCK, kShared, kSharedCount));
  // Also if the rest fails: SQLite's own VFS then takes itself for the only
  // user yet, which it is not.
  level_ = level;
  return LockBytes(fd_, F_UNLCK, kPending, 2);
}

absl::StatusOr<bool> SqliteLock::AnyReserved() const {
  if (level_ > SQLITE_LOCK_SHARED) return true;
  ASSIGN_OR_RETURN(LockType other, LockInTheWay(fd_, F_WRLCK, kReserved, 1));
  return other != F_UNLCK;
}

}  // namespace co
