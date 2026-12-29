// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_byte_locks.h"

#include <fcntl.h>
#include <sys/types.h>

#include <cerrno>
#include <cstdio>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"

namespace co {
namespace {

struct flock Bytes(LockType type, off_t first, off_t count) {
  return {.l_type = type,
          .l_whence = SEEK_SET,
          .l_start = first,
          .l_len = count,
          .l_pid = 0};
}

}  // namespace

absl::Status LockBytes(const bedrock::FileDescriptor &fd, LockType type,
                       off_t first, off_t count) {
  return bedrock::BlockOnPurpose("F_OFD_SETLK does not wait", [&] {
    return bedrock::syscalls::fcntl<F_OFD_SETLK>(fd, Bytes(type, first, count));
  });
}

absl::StatusOr<LockType> LockInTheWay(const bedrock::FileDescriptor &fd,
                                      LockType type, off_t first, off_t count) {
  ASSIGN_OR_RETURN(struct flock found,
                   bedrock::BlockOnPurpose("F_OFD_GETLK does not wait", [&] {
                     return bedrock::syscalls::fcntl<F_OFD_GETLK>(
                         fd, Bytes(type, first, count));
                   }));
  return found.l_type;
}

bool IsBusy(const absl::Status &status) {
  switch (bedrock::StatusToErrno(status)) {
    case EACCES:
    case EAGAIN:
    case ETIMEDOUT:
    case EBUSY:
    case EINTR:
    case ENOLCK:
      return true;
    default:
      return false;
  }
}

}  // namespace co
