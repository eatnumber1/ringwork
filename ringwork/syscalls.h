// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// System calls to co_await: `co_await co::syscalls::pread(fd, buffer, size,
// offset)`.
//
// Each has the name, the arguments and the result of its namesake in
// bedrock/syscalls.h. It goes on the ring where io_uring has the operation, and
// where that may block otherwise; the comment names the ones that never go on
// the ring. In a cancelled request each gives ECANCELED.
//
// One result differs: on the ring pread and pwrite of a pipe or a socket, which
// has no offsets, transfer data and do not give ESPIPE.
//
// None creates a file with a mode: that needs the caller's umask, which a ring
// cannot have for one operation. Use Blocking, and set it on that thread.

#ifndef RINGWORK_SYSCALLS_H_
#define RINGWORK_SYSCALLS_H_

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "ringwork/co.h"

namespace co::syscalls {

Co<absl::StatusOr<size_t>> read(const bedrock::FileDescriptor &fd,
                                void *absl_nonnull buf, size_t count);
Co<absl::StatusOr<size_t>> pread(const bedrock::FileDescriptor &fd,
                                 void *absl_nonnull buf, size_t count,
                                 off_t offset);
Co<absl::StatusOr<size_t>> pwrite(const bedrock::FileDescriptor &fd,
                                  const void *absl_nonnull buf, size_t count,
                                  off_t offset);

// Memory that the kernel has put into the table of a Ring (Ring::
// MakeBufferTable), such as the pages of another program. Nobody can read or
// write it but operations of that ring.
struct RegisteredBuffer {
  // All but the first `count` bytes.
  RegisteredBuffer After(size_t count) const {
    return {.place = place, .offset = offset + count, .size = size - count};
  }

  // In the table.
  uint16_t place = 0;
  // Where in the memory this begins.
  size_t offset = 0;
  size_t size = 0;
};
// Only on a ring: EOPNOTSUPP elsewhere, and EFAULT for a place that is empty.
Co<absl::StatusOr<size_t>> pread(const bedrock::FileDescriptor &fd,
                                 RegisteredBuffer buf, off_t offset);
Co<absl::StatusOr<size_t>> pwrite(const bedrock::FileDescriptor &fd,
                                  RegisteredBuffer buf, off_t offset);

Co<absl::Status> fsync(const bedrock::FileDescriptor &fd);
Co<absl::Status> fdatasync(const bedrock::FileDescriptor &fd);

// EINVAL for O_CREAT and O_TMPFILE. O_CLOEXEC is always added.
Co<absl::StatusOr<bedrock::FileDescriptor>> openat(bedrock::DirFd dirfd,
                                                   std::string_view path,
                                                   int flags);
Co<absl::StatusOr<struct statx>> statx(bedrock::DirFd dirfd,
                                       std::string_view path, int flags,
                                       unsigned int mask);
// The same, but it tries first on this thread, without a wait: 1 us where the
// ring takes 23, because the ring gives each statx to another thread. A name
// that the kernel remembers as missing is ENOENT without the ring too. It goes
// on the ring when the name or the inode is not in memory, and often for a
// symlink that it follows: XFS reads each with a wait, and any file system may
// have to update its access time.
//
// Only below a `dirfd` of a file system that answers from the inode it has in
// memory, as ext4, XFS, btrfs and tmpfs do. NFS and FUSE may ask their server,
// and an overlay asks the ones below it: use statx there. What is mounted below
// `dirfd` goes on the ring by itself. An absolute `path` starts at the root and
// not at `dirfd`, so there it is the root's file system that has to be such a
// one, and nothing checks that.
Co<absl::StatusOr<struct statx>> statx_from_memory(bedrock::DirFd dirfd,
                                                   std::string_view path,
                                                   int flags,
                                                   unsigned int mask);
// Never on the ring: io_uring has none.
Co<absl::StatusOr<ssize_t>> getdents64(const bedrock::FileDescriptor &fd,
                                       void *absl_nonnull dirp, size_t count);

Co<absl::Status> linkat(bedrock::DirFd olddirfd, std::string_view oldpath,
                        bedrock::DirFd newdirfd, std::string_view newpath,
                        int flags);
Co<absl::Status> symlinkat(std::string_view target, bedrock::DirFd newdirfd,
                           std::string_view linkpath);
Co<absl::Status> renameat2(bedrock::DirFd olddirfd, std::string_view oldpath,
                           bedrock::DirFd newdirfd, std::string_view newpath,
                           unsigned int flags);
Co<absl::Status> unlinkat(bedrock::DirFd dirfd, std::string_view path,
                          int flags);

}  // namespace co::syscalls

#endif  // RINGWORK_SYSCALLS_H_
