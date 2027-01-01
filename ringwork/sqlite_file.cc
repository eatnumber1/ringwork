// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_file.h"

#include <bits/types/struct_iovec.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sqlite3.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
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
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/co.h"
#include "ringwork/durable_sync.h"
#include "ringwork/sqlite_byte_locks.h"
#include "ringwork/sqlite_lock.h"
#include "ringwork/sqlite_open.h"
#include "ringwork/sqlite_waits.h"
#include "ringwork/whole_transfers.h"

namespace co {
namespace {

// What of `data` is in memory: how much from its start on.
size_t ReadFromMemory(const bedrock::FileDescriptor &fd,
                      std::span<std::byte> data, off_t offset) {
  struct iovec all = {.iov_base = data.data(), .iov_len = data.size()};
  absl::StatusOr<size_t> got =
      bedrock::BlockOnPurpose("RWF_NOWAIT does not wait for the disk", [&] {
        return bedrock::syscalls::preadv2(fd, std::span(&all, 1), offset,
                                          RWF_NOWAIT);
      });
  // Of any failure the read that may wait has more to say.
  return got.ok() ? *got : 0;
}

Co<absl::Status> SyncOne(DurableSync &sync, bool data_only) {
  co_return co_await sync.Sync(data_only);
}

off_t RoundUp(off_t size, off_t chunk) {
  return chunk > 0 ? (size + chunk - 1) / chunk * chunk : size;
}

}  // namespace

SqliteFile::SqliteFile(SqliteWaits &waits, bedrock::FileDescriptor fd,
                       std::string path, std::string_view vfs_name,
                       Options options)
    : waits_(waits),
      fd_(std::move(fd)),
      path_(std::move(path)),
      vfs_name_(vfs_name),
      options_(options),
      sync_(fd_, path_, options.sync_directory),
      lock_(fd_),
      index_(waits, fd_, path_, options.only_read_index) {}

void SqliteFile::Close() {
  index_.Unmap(/*remove=*/false);
  // The locks go with it.
  waits_.Elsewhere([&] {
    bedrock::LogIfFailed(fd_.Close(),
                         "what is not synced of a file of SQLite's");
  });
  StopBlocking();
}

void SqliteFile::StopBlocking() {
  if (options_.blocks_until_locked) waits_.AwaitAgain();
  options_.blocks_until_locked = false;
}

int SqliteFile::Code(const absl::Status &status, int code) {
  return status.ok() ? SQLITE_OK : waits_.Failed(code, status, path_);
}

int SqliteFile::CodeOfLock(const absl::Status &status, int code) {
  if (IsBusy(status)) return SQLITE_BUSY;
  if (bedrock::StatusToErrno(status) == EPERM) return SQLITE_PERM;
  return Code(status, code);
}

int SqliteFile::Read(std::span<std::byte> data, off_t offset) {
  size_t done = waits_.OnStack() ? ReadFromMemory(fd_, data, offset) : 0;
  std::span<std::byte> rest = data.subspan(done);
  if (rest.empty()) return SQLITE_OK;
  absl::StatusOr<size_t> got =
      waits_.Do(PreadAll, fd_, rest, offset + static_cast<off_t>(done));
  if (!got.ok()) {
    int error = bedrock::StatusToErrno(got.status());
    bool disk = error == EIO || error == ENXIO || error == ERANGE;
    return waits_.Failed(disk ? SQLITE_IOERR_CORRUPTFS : SQLITE_IOERR_READ,
                         got.status(), path_);
  }
  if (*got == rest.size()) return SQLITE_OK;
  std::ranges::fill(rest.subspan(*got), std::byte{});
  return SQLITE_IOERR_SHORT_READ;
}

int SqliteFile::Write(std::span<const std::byte> data, off_t offset) {
  absl::Status status = waits_.Do(PwriteAll, fd_, data, offset);
  if (bedrock::StatusToErrno(status) == ENOSPC) {
    return Code(status, SQLITE_FULL);
  }
  return Code(status, SQLITE_IOERR_WRITE);
}

int SqliteFile::Truncate(off_t size) {
  return Code(waits_.Elsewhere([&] {
    return bedrock::syscalls::ftruncate(fd_, RoundUp(size, chunk_));
  }),
              SQLITE_IOERR_TRUNCATE);
}

int SqliteFile::Sync(int flags) {
  bool data_only = (flags & SQLITE_SYNC_DATAONLY) != 0;
  absl::Status synced = waits_.Do(SyncOne, sync_, data_only);
  if (synced.ok()) ++syncs_;
  return Code(synced, SQLITE_IOERR_FSYNC);
}

int SqliteFile::Size(sqlite3_int64 &size) {
  absl::StatusOr<struct stat> stat =
      bedrock::BlockOnPurpose("the inode of an open file is in memory",
                              [&] { return bedrock::syscalls::fstat(fd_); });
  if (stat.ok()) size = stat->st_size;
  return Code(stat.status(), SQLITE_IOERR_FSTAT);
}

int SqliteFile::Lock(int level) {
  StopBlocking();
  return CodeOfLock(lock_.Raise(level), SQLITE_IOERR_LOCK);
}

int SqliteFile::Unlock(int level) {
  // Never busy: SQLite does not expect that here.
  return Code(lock_.Lower(level), SQLITE_IOERR_UNLOCK);
}

int SqliteFile::CheckReservedLock(int &reserved) {
  absl::StatusOr<bool> any = lock_.AnyReserved();
  reserved = any.ok() && *any ? 1 : 0;
  return Code(any.status(), SQLITE_IOERR_CHECKRESERVEDLOCK);
}

// SQLITE_FCNTL_SIZE_HINT: with a chunk size, takes the room for `size` bytes at
// once. Where the file system can't, the writes take it.
int SqliteFile::MakeRoom(off_t size) {
  if (chunk_ <= 0) return SQLITE_OK;
  absl::Status status = waits_.Elsewhere([&]() -> absl::Status {
    ASSIGN_OR_RETURN(struct stat stat, bedrock::syscalls::fstat(fd_));
    off_t more = RoundUp(size, chunk_) - stat.st_size;
    if (more <= 0) return absl::OkStatus();
    return bedrock::OkIfErrno(
        bedrock::syscalls::fallocate(fd_, 0, stat.st_size, more), EOPNOTSUPP);
  });
  return Code(status, SQLITE_IOERR_WRITE);
}

// Whether the database's name leads to another file now, or to none.
int SqliteFile::HasMoved(int &moved) {
  moved = waits_.Elsewhere([&] {
    absl::StatusOr<struct stat> open = bedrock::syscalls::fstat(fd_);
    absl::StatusOr<struct stat> named = bedrock::syscalls::stat(path_);
    return open.ok() && named.ok() && open->st_ino == named->st_ino &&
                   open->st_dev == named->st_dev
               ? 0
               : 1;
  });
  return SQLITE_OK;
}

namespace {

// Of a flag that is set, or asked for with a negative `argument`.
int SetOrGet(bool &flag, int &argument) {
  if (argument < 0) {
    argument = flag ? 1 : 0;
  } else {
    flag = argument != 0;
  }
  return SQLITE_OK;
}

}  // namespace

int SqliteFile::Control(int operation, void *absl_nullable argument) {
  // https://sqlite.org/c3ref/c_fcntl_begin_atomic_write.html has the type of
  // each argument.
  auto *number = static_cast<int *>(argument);
  auto *size = static_cast<sqlite3_int64 *>(argument);
  switch (operation) {
    case SQLITE_FCNTL_LOCKSTATE:
      *number = lock_.level();
      return SQLITE_OK;
    case SQLITE_FCNTL_LAST_ERRNO:
      *number = waits_.last_errno();
      return SQLITE_OK;
    case SQLITE_FCNTL_CHUNK_SIZE:
      chunk_ = *number;
      return SQLITE_OK;
    case SQLITE_FCNTL_SIZE_HINT:
      return MakeRoom(*size);
    case SQLITE_FCNTL_PERSIST_WAL:
      return SetOrGet(keep_log_, *number);
    case SQLITE_FCNTL_POWERSAFE_OVERWRITE:
      return SetOrGet(options_.safe_overwrite, *number);
    case SQLITE_FCNTL_VFSNAME:
      *static_cast<char **>(argument) =
          sqlite3_mprintf("%s", std::string(vfs_name_).c_str());
      return SQLITE_OK;
    case SQLITE_FCNTL_TEMPFILENAME: {
      std::string directory = WorkingDirectory();
      absl::StatusOr<std::string> path =
          waits_.Elsewhere([&] { return TemporaryPath(directory); });
      if (path.ok()) {
        *static_cast<char **>(argument) = sqlite3_mprintf("%s", path->c_str());
      }
      return Code(path.status(), SQLITE_IOERR_GETTEMPPATH);
    }
    case SQLITE_FCNTL_HAS_MOVED:
      return HasMoved(*number);
    case SQLITE_FCNTL_MMAP_SIZE:
      *size = 0;
      return SQLITE_OK;
    case SQLITE_FCNTL_EXTERNAL_READER: {
      absl::StatusOr<bool> any = index_.AnyReader();
      *number = any.ok() && *any ? 1 : 0;
      return Code(any.status(), SQLITE_IOERR_LOCK);
    }
    case kSyncsOfLog:
      if (!options_.is_log) return SQLITE_NOTFOUND;
      *size = syncs_;
      return SQLITE_OK;
    default:
      return SQLITE_NOTFOUND;
  }
}

int SqliteFile::Characteristics() const {
  return SQLITE_IOCAP_SUBPAGE_READ |
         (options_.safe_overwrite ? SQLITE_IOCAP_POWERSAFE_OVERWRITE : 0);
}

}  // namespace co
