// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_FILE_H_
#define RINGWORK_SQLITE_FILE_H_

#include <sqlite3.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "ringwork/durable_sync.h"
#include "ringwork/sqlite_lock.h"
#include "ringwork/sqlite_waits.h"
#include "ringwork/sqlite_wal_index.h"

namespace co {

// An open file of SQLite's, for a VFS (sqlite_vfs.h). Its methods are those of
// sqlite3_io_methods (https://sqlite.org/c3ref/io_methods.html), and give
// SQLite's codes. They keep the promises that SQLite's own VFS for unix keeps
// (os_unix.c, SQLite 3.53.4): what it says of a method holds here too.
//
// It differs in what cannot be told from outside: a file is never mapped, as a
// look at a page that is not in memory blocks the thread. So PRAGMA mmap_size
// answers 0.
class SqliteFile {
 public:
  struct Options {
    // Whether the first sync is to sync the file's directory too.
    bool sync_directory = false;
    // SQLITE_IOCAP_POWERSAFE_OVERWRITE.
    bool safe_overwrite = true;
    // Whether SqliteWaits::BlockFromNow has been called, until this is locked
    // or closed.
    bool blocks_until_locked = false;
    // Of its -shm.
    bool only_read_index = false;
    // Whether this is a write-ahead log.
    bool is_log = false;
  };
  // For Control, of a write-ahead log alone: the sqlite3_int64 that the
  // argument points to becomes the number of its syncs that did not fail.
  // SQLite keeps the numbers up to 100 for its own.
  static constexpr int kSyncsOfLog = 0x72696e67;
  SqliteFile(SqliteWaits &waits, bedrock::FileDescriptor fd, std::string path,
             std::string_view vfs_name, Options options);
  SqliteFile(const SqliteFile &) = delete;
  SqliteFile &operator=(const SqliteFile &) = delete;
  SqliteFile(SqliteFile &&) = delete;
  SqliteFile &operator=(SqliteFile &&) = delete;
  // After Close.
  ~SqliteFile() = default;

  void Close();
  int Read(std::span<std::byte> data, off_t offset);
  int Write(std::span<const std::byte> data, off_t offset);
  int Truncate(off_t size);
  int Sync(int flags);
  int Size(sqlite3_int64 &size);
  int Lock(int level);
  int Unlock(int level);
  int CheckReservedLock(int &reserved);
  int Control(int operation, void *absl_nullable argument);
  int Characteristics() const;
  SqliteWalIndex &index() { return index_; }

 private:
  int Code(const absl::Status &status, int code);
  int CodeOfLock(const absl::Status &status, int code);
  void StopBlocking();
  int MakeRoom(off_t size);
  int HasMoved(int &moved);

  SqliteWaits &waits_;
  bedrock::FileDescriptor fd_;
  const std::string path_;
  // Of the connection's VFS, which lives longer.
  const std::string_view vfs_name_;
  Options options_;
  bool keep_log_ = false;
  // SQLITE_FCNTL_CHUNK_SIZE.
  off_t chunk_ = 0;
  sqlite3_int64 syncs_ = 0;
  DurableSync sync_;
  SqliteLock lock_;
  SqliteWalIndex index_;
};

}  // namespace co

#endif  // RINGWORK_SQLITE_FILE_H_
