// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_BYTE_LOCKS_H_
#define RINGWORK_SQLITE_BYTE_LOCKS_H_

#include <fcntl.h>
#include <sys/types.h>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace co {

// F_RDLCK, F_WRLCK or F_UNLCK.
using LockType = decltype(flock::l_type);

// A lock of `type` on some bytes of a file. It
// belongs to the open file and not to the process (F_OFD_SETLK, fcntl(2)): so
// two connections of one process lock each other out, and SQLite's own VFS in
// this process or in another one. It doesn't wait: EAGAIN if somebody has them.
// Only the server of a network file system may take its time.
absl::Status LockBytes(const bedrock::FileDescriptor &fd, LockType type,
                       off_t first, off_t count);
// Whether another open file has a lock on any of the bytes that is in the way
// of one of `type`: F_UNLCK if none, and else the type of one of them.
absl::StatusOr<LockType> LockInTheWay(const bedrock::FileDescriptor &fd,
                                      LockType type, off_t first, off_t count);

// Whether `status` says that somebody else has the lock, as SQLite sees it
// (os_unix.c, sqliteErrorFromPosixError, SQLite 3.53.4).
bool IsBusy(const absl::Status &status);

}  // namespace co

#endif  // RINGWORK_SQLITE_BYTE_LOCKS_H_
