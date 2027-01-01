// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_wal_index.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/sqlite_open.h"
#include "ringwork/sqlite_waits.h"
#include "ringwork/sqlite_wal_locks.h"

namespace co {
SqliteWalIndex::SqliteWalIndex(SqliteWaits &waits,
                               const bedrock::FileDescriptor &database,
                               std::string_view path, bool only_read)
    : waits_(waits),
      database_(database),
      path_(absl::StrCat(path, "-shm")),
      only_read_(only_read),
      locks_(file_) {}

int SqliteWalIndex::Map(size_t region, size_t size, bool extend,
                        volatile void *absl_nullable &mapped) {
  // SQLite asks for each region once.
  int code = waits_.Elsewhere([&] { return MapMore(region, size, extend); });
  // The region stays mapped until Unmap, whatever regions_ does.
  mapped = region < regions_.size() ? regions_[region].data() : nullptr;
  if (code == SQLITE_OK && only_read_) return SQLITE_READONLY;
  return code;
}

int SqliteWalIndex::OpenAndJoin() {
  if (!file_.valid()) {
    if (int code = Open(); code != SQLITE_OK) return code;
  }
  if (locks_.joined()) return SQLITE_OK;
  int code = Join();
  // With the file goes a lock that may be left.
  if (code != SQLITE_OK && code != SQLITE_READONLY_CANTINIT) {
    file_ = bedrock::FileDescriptor();
  }
  return code;
}

int SqliteWalIndex::MapMore(size_t region, size_t size, bool extend) {
  if (int code = OpenAndJoin(); code != SQLITE_OK) return code;
  absl::StatusOr<struct stat> stat = bedrock::syscalls::fstat(file_);
  if (!stat.ok()) {
    return waits_.Failed(SQLITE_IOERR_SHMSIZE, stat.status(), path_);
  }
  auto there = static_cast<size_t>(stat->st_size);
  size_t needed = (region + 1) * size;
  if (there < needed) {
    if (!extend) return SQLITE_OK;
    if (absl::Status extended = Extend(there, needed); !extended.ok()) {
      return waits_.Failed(SQLITE_IOERR_SHMSIZE, extended, path_);
    }
  }
  return MapFile(region + 1, size);
}

int SqliteWalIndex::MapFile(size_t regions, size_t size) {
  while (regions_.size() < regions) {
    absl::StatusOr<void *> memory = bedrock::syscalls::mmap(
        nullptr, size, only_read_ ? PROT_READ : PROT_READ | PROT_WRITE,
        MAP_SHARED, file_, static_cast<off_t>(regions_.size() * size));
    if (!memory.ok()) {
      return waits_.Failed(SQLITE_IOERR_SHMMAP, memory.status(), path_);
    }
    regions_.push_back(
        bedrock::SpanOf(static_cast<std::byte *>(*memory), size));
    // The page faults of the first uses, here in the pool: at a write ext4
    // waits for its journal, and so for the disk.
    bedrock::LogIfFailed(
        bedrock::syscalls::madvise(
            bedrock::SpanOf(static_cast<char *>(*memory), size),
            only_read_ ? MADV_POPULATE_READ : MADV_POPULATE_WRITE),
        "the first uses of the index of a log may wait for the disk");
  }
  return SQLITE_OK;
}

// Writes each new byte, so that a full disk is an error here, and not a SIGBUS
// where SQLite writes to the memory. It leaves no gap: ext4 fills one with
// zeros that the next fsync of any file takes to the disk, and then each page's
// next use waits for the journal.
absl::Status SqliteWalIndex::Extend(size_t from, size_t to) {
  constexpr std::array<std::byte, 4096> kZeros = {};
  while (from < to) {
    ASSIGN_OR_RETURN(size_t written, bedrock::syscalls::pwrite(
                                         file_, kZeros.data(),
                                         std::min(kZeros.size(), to - from),
                                         static_cast<off_t>(from)));
    from += written;
  }
  return absl::OkStatus();
}

int SqliteWalIndex::Open() {
  absl::StatusOr<struct stat> database = bedrock::syscalls::fstat(database_);
  if (!database.ok()) {
    return waits_.Failed(SQLITE_IOERR_FSTAT, database.status(), path_);
  }
  // Whoever can use the database can use this file.
  absl::StatusOr<bedrock::FileDescriptor> opened =
      absl::UnknownError("not to be written");
  if (!only_read_) {
    opened = OpenWithMode(path_, O_RDWR | O_CREAT | O_NOFOLLOW,
                          database->st_mode & ACCESSPERMS);
  }
  if (!opened.ok()) {
    opened = bedrock::syscalls::open(path_, O_RDONLY | O_NOFOLLOW);
    only_read_ = true;
  }
  if (!opened.ok()) {
    return waits_.Failed(SQLITE_CANTOPEN, opened.status(), path_);
  }
  TakeOwner(*opened, *database);
  file_ = *std::move(opened);
  return SQLITE_OK;
}

int SqliteWalIndex::Join() {
  auto empty = [&] {
    // SQLite's own leaves these 3 bytes too, to tell this from other causes.
    constexpr off_t kLeft = 3;
    return bedrock::syscalls::ftruncate(file_, kLeft);
  };
  SqliteWalLocks::Joined joined = locks_.Join(only_read_, empty);
  if (joined.status.ok()) return joined.code;
  return waits_.Failed(joined.code, joined.status, path_);
}

int SqliteWalIndex::Lock(int first, int count, int flags) {
  return locks_.Lock(first, count, flags);
}

void SqliteWalIndex::Unmap(bool remove) {
  if (!file_.valid()) return;
  waits_.Elsewhere([&] {
    for (std::span<std::byte> region : regions_) {
      bedrock::LogIfFailed(
          bedrock::syscalls::munmap(region.data(), region.size()),
          "the index of a log stays in memory");
    }
    regions_.clear();
    // SQLite asks for this alone when it is the last one at the database.
    if (remove) {
      bedrock::LogIfFailed(bedrock::syscalls::unlink(path_),
                           "the index of a log stays behind");
    }
    // The locks go with it.
    file_ = bedrock::FileDescriptor();
  });
  locks_.Forget();
}

absl::StatusOr<bool> SqliteWalIndex::AnyReader() const {
  if (!file_.valid()) return false;
  return locks_.AnyReader();
}

}  // namespace co
