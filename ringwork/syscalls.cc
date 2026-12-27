// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/syscalls.h"

#include <fcntl.h>
#include <liburing.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd_raw.h"
#include "bedrock/msan.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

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

// read(2): the most that one call transfers. It fits in an entry and in an
// answer.
unsigned Count(size_t count) {
  return static_cast<unsigned>(std::min<size_t>(count, 0x7ffff000));
}

}  // namespace

Co<absl::StatusOr<size_t>> read(const FileDescriptor &fd, void *buf,
                                size_t count) {
  // -1: at the file's own offset, and moves it.
  const absl::StatusOr<int> got = co_await OnRing(
      "read",
      [&](RingEntry &entry) {
        io_uring_prep_read(&entry.sqe, FdAccess::Get(fd), buf, Count(count),
                           static_cast<__u64>(-1));
      },
      [&] { return Answer(bedrock::syscalls::read(fd, buf, Count(count))); });
  if (got.ok()) bedrock::KernelWrote(buf, static_cast<size_t>(*got));
  co_return got;
}

Co<absl::StatusOr<size_t>> pread(const FileDescriptor &fd, void *buf,
                                 size_t count, off_t offset) {
  // On the ring -1 would mean the file's own offset.
  if (offset < 0) co_return bedrock::ErrnoToStatus(EINVAL, "pread");
  const absl::StatusOr<int> got = co_await OnRing(
      "pread",
      [&](RingEntry &entry) {
        io_uring_prep_read(&entry.sqe, FdAccess::Get(fd), buf, Count(count),
                           static_cast<__u64>(offset));
      },
      [&] {
        return Answer(bedrock::syscalls::pread(fd, buf, Count(count), offset));
      });
  if (got.ok()) bedrock::KernelWrote(buf, static_cast<size_t>(*got));
  co_return got;
}

Co<absl::StatusOr<size_t>> pwrite(const FileDescriptor &fd, const void *buf,
                                  size_t count, off_t offset) {
  if (offset < 0) co_return bedrock::ErrnoToStatus(EINVAL, "pwrite");
  co_return co_await OnRing(
      "pwrite",
      [&](RingEntry &entry) {
        io_uring_prep_write(&entry.sqe, FdAccess::Get(fd), buf, Count(count),
                            static_cast<__u64>(offset));
      },
      [&] {
        return Answer(bedrock::syscalls::pwrite(fd, buf, Count(count), offset));
      });
}

Co<absl::Status> fsync(const FileDescriptor &fd) {
  co_return (co_await OnRing(
                 "fsync",
                 [&](RingEntry &entry) {
                   io_uring_prep_fsync(&entry.sqe, FdAccess::Get(fd), 0);
                 },
                 [&] { return Answer(bedrock::syscalls::fsync(fd)); }))
      .status();
}

Co<absl::Status> fdatasync(const FileDescriptor &fd) {
  co_return (co_await OnRing(
                 "fdatasync",
                 [&](RingEntry &entry) {
                   io_uring_prep_fsync(&entry.sqe, FdAccess::Get(fd),
                                       IORING_FSYNC_DATASYNC);
                 },
                 [&] { return Answer(bedrock::syscalls::fdatasync(fd)); }))
      .status();
}

Co<absl::StatusOr<FileDescriptor>> openat(DirFd dirfd, std::string_view path,
                                          int flags) {
  if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
    co_return bedrock::ErrnoToStatus(EINVAL, "openat without a mode");
  }
  const std::string name(path);
  const absl::StatusOr<int> opened = co_await OnRing(
      "openat",
      [&](RingEntry &entry) {
        io_uring_prep_openat(&entry.sqe, FdAccess::Get(dirfd), name.c_str(),
                             flags | O_CLOEXEC, 0);
      },
      [&] {
        absl::StatusOr<FileDescriptor> fd =
            bedrock::syscalls::openat(dirfd, name, flags);
        return fd.ok() ? FdAccess::Release(*std::move(fd))
                       : Answer(fd.status());
      });
  if (!opened.ok()) co_return opened.status();
  co_return FdAccess::Wrap(*opened);
}

Co<absl::StatusOr<struct statx>> statx(DirFd dirfd, std::string_view path,
                                       int flags, unsigned int mask) {
  const std::string name(path);
  struct statx found = {};
  const absl::StatusOr<int> done = co_await OnRing(
      "statx",
      [&](RingEntry &entry) {
        io_uring_prep_statx(&entry.sqe, FdAccess::Get(dirfd), name.c_str(),
                            flags, mask, &found);
      },
      [&] {
        const absl::StatusOr<struct statx> answer =
            bedrock::syscalls::statx(dirfd, name, flags, mask);
        if (!answer.ok()) return Answer(answer.status());
        found = *answer;
        return 0;
      });
  if (!done.ok()) co_return done.status();
  co_return found;
}

Co<absl::StatusOr<ssize_t>> getdents64(const FileDescriptor &fd, void *dirp,
                                       size_t count) {
  co_return co_await Blocking([&] {
    return Answer(bedrock::syscalls::getdents64(fd, dirp, Count(count)));
  });
}

Co<absl::Status> linkat(DirFd olddirfd, std::string_view oldpath,
                        DirFd newdirfd, std::string_view newpath, int flags) {
  const std::string from(oldpath);
  const std::string to(newpath);
  co_return (co_await OnRing(
                 "linkat",
                 [&](RingEntry &entry) {
                   io_uring_prep_linkat(&entry.sqe, FdAccess::Get(olddirfd),
                                        from.c_str(), FdAccess::Get(newdirfd),
                                        to.c_str(), flags);
                 },
                 [&] {
                   return Answer(bedrock::syscalls::linkat(
                       olddirfd, from, newdirfd, to, flags));
                 }))
      .status();
}

Co<absl::Status> symlinkat(std::string_view target, DirFd newdirfd,
                           std::string_view linkpath) {
  const std::string text(target);
  const std::string name(linkpath);
  co_return (
      co_await OnRing(
          "symlinkat",
          [&](RingEntry &entry) {
            io_uring_prep_symlinkat(&entry.sqe, text.c_str(),
                                    FdAccess::Get(newdirfd), name.c_str());
          },
          [&] {
            return Answer(bedrock::syscalls::symlinkat(text, newdirfd, name));
          }))
      .status();
}

Co<absl::Status> renameat2(DirFd olddirfd, std::string_view oldpath,
                           DirFd newdirfd, std::string_view newpath,
                           unsigned int flags) {
  const std::string from(oldpath);
  const std::string to(newpath);
  co_return (co_await OnRing(
                 "renameat2",
                 [&](RingEntry &entry) {
                   io_uring_prep_renameat(&entry.sqe, FdAccess::Get(olddirfd),
                                          from.c_str(), FdAccess::Get(newdirfd),
                                          to.c_str(), flags);
                 },
                 [&] {
                   return Answer(bedrock::syscalls::renameat2(
                       olddirfd, from, newdirfd, to, flags));
                 }))
      .status();
}

Co<absl::Status> unlinkat(DirFd dirfd, std::string_view path, int flags) {
  const std::string name(path);
  co_return (co_await OnRing(
                 "unlinkat",
                 [&](RingEntry &entry) {
                   io_uring_prep_unlinkat(&entry.sqe, FdAccess::Get(dirfd),
                                          name.c_str(), flags);
                 },
                 [&] {
                   return Answer(
                       bedrock::syscalls::unlinkat(dirfd, name, flags));
                 }))
      .status();
}

}  // namespace co::syscalls
