// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/syscalls.h"

#include <fcntl.h>
#include <liburing.h>
#include <liburing/io_uring.h>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/fd_raw.h"
#include "bedrock/msan.h"
#include "bedrock/path_for_kernel.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/registered_buffer.h"
#include "ringwork/status_macros.h"

// A coroutine keeps a copy of each name it is given, because the kernel wants
// it with a NUL at its end.
namespace co::syscalls {
namespace {

using ::bedrock::DirFd;
using ::bedrock::FdAccess;
using ::bedrock::FileDescriptor;

// What a call answered, as the kernel puts it.
int Answer(const absl::Status &status) {
  return -bedrock::StatusToErrno(status);
}
template <typename Size>
int Answer(const absl::StatusOr<Size> &size) {
  return size.ok() ? static_cast<int>(*size) : Answer(size.status());
}

// The descriptor is the caller's from here.
int AnswerOfOpen(absl::StatusOr<FileDescriptor> fd) {
  return fd.ok() ? FdAccess::Release(*std::move(fd)) : Answer(fd.status());
}

absl::StatusOr<FileDescriptor> Owned(absl::StatusOr<int> opened) {
  ASSIGN_OR_RETURN(int fd, std::move(opened));
  return FdAccess::Wrap(fd);
}

int StatvfsInto(const FileDescriptor &fd, struct statvfs &found) {
  absl::StatusOr<struct statvfs> answer = bedrock::syscalls::fstatvfs(fd);
  if (!answer.ok()) return Answer(answer.status());
  found = *answer;
  return 0;
}

int MntOptsInto(uint64_t mnt_id, std::string &options) {
  absl::StatusOr<std::string> answer =
      bedrock::syscalls::statmount_mnt_opts(mnt_id);
  if (!answer.ok()) return Answer(answer.status());
  options = *std::move(answer);
  return 0;
}

// read(2): the most that one call transfers. It fits in an entry and in an
// answer.
unsigned Count(size_t count) {
  constexpr size_t kMost = 0x7ffff000;  // read(2), NOTES
  return static_cast<unsigned>(std::min(count, kMost));
}

// The calling thread waits for as long as it takes.
int WaitFor(const FileDescriptor &fd, int16_t events) {
  // poll(2) ignores such a descriptor, and would wait for ever.
  if (!fd.valid()) return -EBADF;
  return Answer(bedrock::syscalls::poll(fd, events, -1));
}

// What stands for the address in a registered buffer that is not memory of this
// process: how far it is from the buffer's start (io_uring/rsrc.c:
// io_import_fixed, Linux v7.3).
void SetPlaceIn(const RegisteredBuffer &buf, RingEntry &entry) {
  entry.sqe.addr = buf.offset;
}

// Only a ring has registered buffers.
int NoTable() { return -EOPNOTSUPP; }

// Fails when a name on the way is not in memory, or on another mount.
absl::StatusOr<struct statx> StatInMemory(DirFd dirfd, std::string_view path,
                                          int flags, unsigned int mask) {
  if (path.empty()) return bedrock::syscalls::statx(dirfd, path, flags, mask);
  int follow = (flags & AT_SYMLINK_NOFOLLOW) != 0 ? O_NOFOLLOW : 0;
  ASSIGN_OR_RETURN(FileDescriptor file, bedrock::syscalls::openat2(
                                            dirfd, path, O_PATH | follow,
                                            RESOLVE_CACHED | RESOLVE_NO_XDEV));
  return bedrock::syscalls::statx(file, "", AT_EMPTY_PATH, mask);
}

}  // namespace

Co<absl::StatusOr<size_t>> read(const FileDescriptor &fd,
                                void *absl_nonnull buf, size_t count) {
  // -1: at the file's own offset, and moves it.
  absl::StatusOr<int> got = co_await OnRing(
      "read",
      [&](RingEntry &entry) {
        io_uring_prep_read(&entry.sqe, -1, buf, Count(count),
                           static_cast<uint64_t>(-1));
        entry.SetFd(fd);
      },
      [&] { return Answer(bedrock::syscalls::read(fd, buf, Count(count))); });
  if (got.ok()) bedrock::KernelWrote(buf, static_cast<size_t>(*got));
  co_return got;
}

Co<absl::StatusOr<size_t>> pread(const FileDescriptor &fd,
                                 void *absl_nonnull buf, size_t count,
                                 off_t offset) {
  // On the ring -1 would mean the file's own offset.
  if (offset < 0) co_return bedrock::ErrnoToStatus(EINVAL, "pread");
  absl::StatusOr<int> got = co_await OnRing(
      "pread",
      [&](RingEntry &entry) {
        io_uring_prep_read(&entry.sqe, -1, buf, Count(count),
                           static_cast<uint64_t>(offset));
        entry.SetFd(fd);
      },
      [&] {
        return Answer(bedrock::syscalls::pread(fd, buf, Count(count), offset));
      });
  if (got.ok()) bedrock::KernelWrote(buf, static_cast<size_t>(*got));
  co_return got;
}

Co<absl::StatusOr<size_t>> pwrite(const FileDescriptor &fd,
                                  const void *absl_nonnull buf, size_t count,
                                  off_t offset) {
  if (offset < 0) co_return bedrock::ErrnoToStatus(EINVAL, "pwrite");
  co_return co_await OnRing(
      "pwrite",
      [&](RingEntry &entry) {
        io_uring_prep_write(&entry.sqe, -1, buf, Count(count),
                            static_cast<uint64_t>(offset));
        entry.SetFd(fd);
      },
      [&] {
        return Answer(bedrock::syscalls::pwrite(fd, buf, Count(count), offset));
      });
}

Co<absl::StatusOr<size_t>> pread(const FileDescriptor &fd, RegisteredBuffer buf,
                                 off_t offset) {
  if (offset < 0) co_return bedrock::ErrnoToStatus(EINVAL, "pread");
  co_return co_await OnRing(
      "pread to a registered buffer",
      [&](RingEntry &entry) {
        io_uring_prep_read_fixed(&entry.sqe, -1, nullptr, Count(buf.size),
                                 static_cast<uint64_t>(offset), buf.place);
        SetPlaceIn(buf, entry);
        entry.SetFd(fd);
      },
      NoTable);
}

Co<absl::StatusOr<size_t>> pwrite(const FileDescriptor &fd,
                                  RegisteredBuffer buf, off_t offset) {
  if (offset < 0) co_return bedrock::ErrnoToStatus(EINVAL, "pwrite");
  co_return co_await OnRing(
      "pwrite of a registered buffer",
      [&](RingEntry &entry) {
        io_uring_prep_write_fixed(&entry.sqe, -1, nullptr, Count(buf.size),
                                  static_cast<uint64_t>(offset), buf.place);
        SetPlaceIn(buf, entry);
        entry.SetFd(fd);
      },
      NoTable);
}

Co<absl::Status> fsync(const FileDescriptor &fd) {
  co_return (co_await OnRing(
                 "fsync",
                 [&](RingEntry &entry) {
                   io_uring_prep_fsync(&entry.sqe, -1, 0);
                   entry.SetFd(fd);
                 },
                 [&] { return Answer(bedrock::syscalls::fsync(fd)); }))
      .status();
}

Co<absl::Status> fdatasync(const FileDescriptor &fd) {
  co_return (co_await OnRing(
                 "fdatasync",
                 [&](RingEntry &entry) {
                   io_uring_prep_fsync(&entry.sqe, -1, IORING_FSYNC_DATASYNC);
                   entry.SetFd(fd);
                 },
                 [&] { return Answer(bedrock::syscalls::fdatasync(fd)); }))
      .status();
}

Co<absl::StatusOr<int16_t>> poll_add(const FileDescriptor &fd, int16_t events) {
  co_return co_await OnRing(
      "poll_add",
      [&](RingEntry &entry) {
        io_uring_prep_poll_add(&entry.sqe, -1, static_cast<uint16_t>(events));
        entry.SetFd(fd);
      },
      [&] { return WaitFor(fd, events); });
}

Co<absl::StatusOr<FileDescriptor>> openat(DirFd dirfd, std::string_view path,
                                          int flags) {
  if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
    co_return bedrock::ErrnoToStatus(EINVAL, "openat without a mode");
  }
  std::string name = bedrock::PathForKernel(path);
  co_return Owned(co_await OnRing(
      "openat",
      [&](RingEntry &entry) {
        io_uring_prep_openat(&entry.sqe, -1, name.c_str(), flags | O_CLOEXEC,
                             0);
        entry.SetFd(dirfd);
      },
      [&] {
        return AnswerOfOpen(bedrock::syscalls::openat(dirfd, name, flags));
      }));
}

Co<absl::StatusOr<struct statx>> statx(DirFd dirfd, std::string_view path,
                                       int flags, unsigned int mask) {
  std::string name = bedrock::PathForKernel(path);
  struct statx found = {};
  absl::StatusOr<int> done = co_await OnRing(
      "statx",
      [&](RingEntry &entry) {
        io_uring_prep_statx(&entry.sqe, -1, name.c_str(), flags, mask, &found);
        entry.SetFd(dirfd);
      },
      [&] {
        absl::StatusOr<struct statx> answer =
            bedrock::syscalls::statx(dirfd, name, flags, mask);
        if (!answer.ok()) return Answer(answer.status());
        found = *answer;
        return 0;
      });
  CO_RETURN_IF_ERROR(done.status());
  co_return found;
}

Co<absl::Status> quotactl_fd(const FileDescriptor &fd, int cmd, int id,
                             std::span<std::byte> data) {
  absl::StatusOr<int> done = co_await Blocking([&] {
    return Answer(bedrock::syscalls::quotactl_fd(fd, cmd, id, data));
  });
  co_return done.status();
}

Co<absl::StatusOr<std::string>> statmount_mnt_opts(uint64_t mnt_id) {
  std::string options;
  absl::StatusOr<int> done =
      co_await Blocking([&] { return MntOptsInto(mnt_id, options); });
  CO_RETURN_IF_ERROR(done.status());
  co_return options;
}

Co<absl::StatusOr<struct statx>> statx_from_memory(DirFd dirfd,
                                                   std::string_view path,
                                                   int flags,
                                                   unsigned int mask) {
  std::string name = bedrock::PathForKernel(path);
  // Other flags and fields may take a wait.
  constexpr int kFlags = AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT;
  constexpr unsigned int kMask = STATX_BASIC_STATS | STATX_BTIME;
  if ((flags & ~kFlags) == 0 && (mask & ~kMask) == 0 &&
      !co_await IsCancelled()) {
    absl::StatusOr<struct statx> found = bedrock::BlockOnPurpose(
        "RESOLVE_CACHED does not wait, and the inode is in memory",
        [&] { return StatInMemory(dirfd, name, flags, mask); });
    // Without a wait there is an ENOENT only for a name that the kernel
    // remembers as missing, and an EAGAIN for one that it does not know
    // (fs/namei.c:lookup_fast and step_into, Linux v6.18).
    if (found.ok() || bedrock::StatusToErrno(found.status()) == ENOENT) {
      co_return found;
    }
  }
  co_return co_await statx(dirfd, name, flags, mask);
}

Co<absl::StatusOr<size_t>> getxattr(std::string_view path,
                                    std::string_view name,
                                    void *absl_nullable value, size_t size) {
  std::string of = bedrock::PathForKernel(path);
  std::string called = bedrock::PathForKernel(name);
  absl::StatusOr<int> got = co_await OnRing(
      "getxattr",
      [&](RingEntry &entry) {
        io_uring_prep_getxattr(&entry.sqe, called.c_str(),
                               static_cast<char *>(value), of.c_str(),
                               Count(size));
      },
      [&] {
        return Answer(
            bedrock::syscalls::getxattr(of, called, value, Count(size)));
      });
  if (got.ok() && size != 0) {
    bedrock::KernelWrote(value, static_cast<size_t>(*got));
  }
  co_return got;
}

Co<absl::StatusOr<size_t>> listxattr(std::string_view path,
                                     void *absl_nullable list, size_t size) {
  std::string of = bedrock::PathForKernel(path);
  co_return co_await Blocking([&] {
    return Answer(bedrock::syscalls::listxattr(of, static_cast<char *>(list),
                                               Count(size)));
  });
}

Co<absl::StatusOr<ssize_t>> getdents64(const FileDescriptor &fd,
                                       void *absl_nonnull dirp, size_t count) {
  co_return co_await Blocking([&] {
    return Answer(bedrock::syscalls::getdents64(fd, dirp, Count(count)));
  });
}

Co<absl::StatusOr<struct statvfs>> fstatvfs(const FileDescriptor &fd) {
  struct statvfs found = {};
  absl::StatusOr<int> done =
      co_await Blocking([&] { return StatvfsInto(fd, found); });
  CO_RETURN_IF_ERROR(done.status());
  co_return found;
}

Co<absl::StatusOr<size_t>> readlinkat(DirFd dirfd, std::string_view path,
                                      void *absl_nonnull buf, size_t size) {
  std::string name = bedrock::PathForKernel(path);
  co_return co_await Blocking([&] {
    return Answer(bedrock::syscalls::readlinkat(
        dirfd, name, static_cast<char *>(buf), Count(size)));
  });
}

Co<absl::StatusOr<FileDescriptor>> open_by_handle_at(
    const FileDescriptor &mount_fd, const file_handle &handle, int flags) {
  co_return Owned(co_await Blocking([&] {
    return AnswerOfOpen(
        bedrock::syscalls::open_by_handle_at(mount_fd, handle, flags));
  }));
}

Co<absl::Status> linkat(DirFd olddirfd, std::string_view oldpath,
                        DirFd newdirfd, std::string_view newpath, int flags) {
  std::string from = bedrock::PathForKernel(oldpath);
  std::string to = bedrock::PathForKernel(newpath);
  co_return (co_await OnRing(
                 "linkat",
                 [&](RingEntry &entry) {
                   io_uring_prep_linkat(&entry.sqe, -1, from.c_str(), -1,
                                        to.c_str(), flags);
                   entry.SetFd(olddirfd);
                   entry.SetNewDirectory(newdirfd);
                 },
                 [&] {
                   return Answer(bedrock::syscalls::linkat(
                       olddirfd, from, newdirfd, to, flags));
                 }))
      .status();
}

Co<absl::Status> symlinkat(std::string_view target, DirFd newdirfd,
                           std::string_view linkpath) {
  std::string text = bedrock::PathForKernel(target);
  std::string name = bedrock::PathForKernel(linkpath);
  co_return (
      co_await OnRing(
          "symlinkat",
          [&](RingEntry &entry) {
            io_uring_prep_symlinkat(&entry.sqe, text.c_str(), -1, name.c_str());
            entry.SetFd(newdirfd);
          },
          [&] {
            return Answer(bedrock::syscalls::symlinkat(text, newdirfd, name));
          }))
      .status();
}

Co<absl::Status> renameat2(DirFd olddirfd, std::string_view oldpath,
                           DirFd newdirfd, std::string_view newpath,
                           unsigned int flags) {
  std::string from = bedrock::PathForKernel(oldpath);
  std::string to = bedrock::PathForKernel(newpath);
  co_return (co_await OnRing(
                 "renameat2",
                 [&](RingEntry &entry) {
                   io_uring_prep_renameat(&entry.sqe, -1, from.c_str(), -1,
                                          to.c_str(), flags);
                   entry.SetFd(olddirfd);
                   entry.SetNewDirectory(newdirfd);
                 },
                 [&] {
                   return Answer(bedrock::syscalls::renameat2(
                       olddirfd, from, newdirfd, to, flags));
                 }))
      .status();
}

Co<absl::Status> unlinkat(DirFd dirfd, std::string_view path, int flags) {
  std::string name = bedrock::PathForKernel(path);
  co_return (co_await OnRing(
                 "unlinkat",
                 [&](RingEntry &entry) {
                   io_uring_prep_unlinkat(&entry.sqe, -1, name.c_str(), flags);
                   entry.SetFd(dirfd);
                 },
                 [&] {
                   return Answer(
                       bedrock::syscalls::unlinkat(dirfd, name, flags));
                 }))
      .status();
}

}  // namespace co::syscalls
