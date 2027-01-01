// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_WAL_INDEX_H_
#define RINGWORK_SQLITE_WAL_INDEX_H_

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "ringwork/sqlite_waits.h"
#include "ringwork/sqlite_wal_locks.h"

namespace co {

// One connection's hold on the index of a write-ahead log: the -shm file, which
// all connections map (https://sqlite.org/walformat.html, "The WAL-Index
// File"). The methods are those of sqlite3_io_methods, and give SQLite's codes.
//
// Everybody maps the file, so a look at a page that the kernel has taken away
// blocks the thread, as in any memory of a program. So may the first write to a
// page after the kernel has written it to the disk, which it does some 30 s
// after a change.
class SqliteWalIndex {
 public:
  // `path` is the database's. It has a parameter readonly_shm if `only_read`.
  SqliteWalIndex(SqliteWaits &waits, const bedrock::FileDescriptor &database,
                 std::string_view path, bool only_read);
  SqliteWalIndex(const SqliteWalIndex &) = delete;
  SqliteWalIndex &operator=(const SqliteWalIndex &) = delete;
  SqliteWalIndex(SqliteWalIndex &&) = delete;
  SqliteWalIndex &operator=(SqliteWalIndex &&) = delete;
  // After Unmap.
  ~SqliteWalIndex() = default;

  // Region `region` of `size` bytes in `mapped`, or null if the file is too
  // short and is not to be extended.
  int Map(size_t region, size_t size, bool extend,
          volatile void *absl_nullable &mapped);
  // `flags`: SQLITE_SHM_LOCK or _UNLOCK, with _SHARED or _EXCLUSIVE.
  int Lock(int first, int count, int flags);
  void Unmap(bool remove);

  // Whether another connection has a lock that a reader has.
  absl::StatusOr<bool> AnyReader() const;

 private:
  // These may block.
  int Open();
  int Join();
  int OpenAndJoin();
  int MapMore(size_t region, size_t size, bool extend);
  // Of a file that is long enough: has `regions` of them in memory.
  int MapFile(size_t regions, size_t size);
  absl::Status Extend(size_t from, size_t to);

  SqliteWaits &waits_;
  const bedrock::FileDescriptor &database_;
  const std::string path_;
  bool only_read_;
  bedrock::FileDescriptor file_;
  SqliteWalLocks locks_;
  std::vector<std::span<std::byte>> regions_;
};

}  // namespace co

#endif  // RINGWORK_SQLITE_WAL_INDEX_H_
