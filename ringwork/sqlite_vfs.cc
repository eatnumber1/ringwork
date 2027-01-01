// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_vfs.h"

#include <liburing.h>
#include <linux/time_types.h>
#include <sqlite3.h>
#include <sys/types.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/sqlite_file.h"
#include "ringwork/sqlite_open.h"
#include "ringwork/sqlite_waits.h"

// SQLite as it is copies the header of the index while another thread writes
// it. The patches bring this file (third_party/sqlite/README.md).
#if !__has_include(<sqlite3_wal_header.h>)
#error "SQLite lacks the patches; fix: third_party/sqlite/README.md of ringwork"
#endif

namespace co {
namespace {

// What SQLite allocates for a file: `base`, which it knows, and ours.
struct OpenFile {
  sqlite3_file base;
  SqliteFile *absl_nullable file;
};

SqliteFile &Of(sqlite3_file *absl_nonnull file) {
  return *reinterpret_cast<OpenFile *>(file)->file;
}

int Close(sqlite3_file *absl_nonnull file) {
  // SQLite takes no error from here.
  std::unique_ptr<SqliteFile> closed(&Of(file));
  closed->Close();
  return SQLITE_OK;
}
int Read(sqlite3_file *absl_nonnull file, void *absl_nonnull data, int size,
         sqlite3_int64 offset) {
  return Of(file).Read(bedrock::SpanOf(static_cast<std::byte *>(data),
                                       static_cast<size_t>(size)),
                       offset);
}
int Write(sqlite3_file *absl_nonnull file, const void *absl_nonnull data,
          int size, sqlite3_int64 offset) {
  return Of(file).Write(bedrock::SpanOf(static_cast<const std::byte *>(data),
                                        static_cast<size_t>(size)),
                        offset);
}
int Truncate(sqlite3_file *absl_nonnull file, sqlite3_int64 size) {
  return Of(file).Truncate(size);
}
int Sync(sqlite3_file *absl_nonnull file, int flags) {
  return Of(file).Sync(flags);
}
int Size(sqlite3_file *absl_nonnull file, sqlite3_int64 *absl_nonnull size) {
  return Of(file).Size(*size);
}
int Lock(sqlite3_file *absl_nonnull file, int level) {
  return Of(file).Lock(level);
}
int Unlock(sqlite3_file *absl_nonnull file, int level) {
  return Of(file).Unlock(level);
}
int CheckReservedLock(sqlite3_file *absl_nonnull file,
                      int *absl_nonnull reserved) {
  return Of(file).CheckReservedLock(*reserved);
}
int Control(sqlite3_file *absl_nonnull file, int operation,
            void *absl_nullable argument) {
  return Of(file).Control(operation, argument);
}
int SectorSize(sqlite3_file *absl_nonnull /*file*/) {
  // SQLITE_DEFAULT_SECTOR_SIZE of SQLite 3.53.4.
  constexpr int kSector = 4096;
  return kSector;
}
int Characteristics(sqlite3_file *absl_nonnull file) {
  return Of(file).Characteristics();
}
int ShmMap(sqlite3_file *absl_nonnull file, int region, int size, int extend,
           volatile void *absl_nullable *absl_nonnull mapped) {
  return Of(file).index().Map(static_cast<size_t>(region),
                              static_cast<size_t>(size), extend != 0, *mapped);
}
int ShmLock(sqlite3_file *absl_nonnull file, int first, int count, int flags) {
  return Of(file).index().Lock(first, count, flags);
}
// Two fences alone do not order two threads unless they also read and write one
// atomic object between them. So each barrier changes this one: of any two the
// later reads what the earlier wrote, and sees all that its thread had seen.
// bedrock's proof that a header of the log's index is never torn rests on that
// (bedrock/sqlite_proof/proof_only/release_acquire.h).
constinit std::atomic<uint32_t> barriers = 0;
void ShmBarrier(sqlite3_file *absl_nonnull /*file*/) {
  barriers.fetch_add(0, std::memory_order_seq_cst);
}
int ShmUnmap(sqlite3_file *absl_nonnull file, int remove) {
  Of(file).index().Unmap(remove != 0);
  return SQLITE_OK;
}
// The third version adds files that are mapped into memory.
constexpr sqlite3_io_methods kMethods = {
    .iVersion = 2,
    .xClose = Close,
    .xRead = Read,
    .xWrite = Write,
    .xTruncate = Truncate,
    .xSync = Sync,
    .xFileSize = Size,
    .xLock = Lock,
    .xUnlock = Unlock,
    .xCheckReservedLock = CheckReservedLock,
    .xFileControl = Control,
    .xSectorSize = SectorSize,
    .xDeviceCharacteristics = Characteristics,
    .xShmMap = ShmMap,
    .xShmLock = ShmLock,
    .xShmBarrier = ShmBarrier,
    .xShmUnmap = ShmUnmap,
    .xFetch = nullptr,
    .xUnfetch = nullptr,
};

// xSleep, which SQLite's busy handler calls (PRAGMA busy_timeout).
Co<absl::Status> SleepFor(int microseconds) {
  absl::Duration duration = absl::Microseconds(microseconds);
  timespec sleep = absl::ToTimespec(duration);
  __kernel_timespec time = {.tv_sec = sleep.tv_sec, .tv_nsec = sleep.tv_nsec};
  absl::Status slept = (co_await OnRing(
                            "timeout",
                            [&](RingEntry &entry) {
                              // cannot signal: a lock that another process
                              // gives up. It bounds how long SQLite's busy
                              // handler lets pass before it asks again.
                              io_uring_prep_timeout(&entry.sqe, &time, 0, 0);
                            },
                            [&] {
                              return -bedrock::StatusToErrno(
                                  bedrock::syscalls::nanosleep(sleep));
                            }))
                           .status();
  // How a timeout of the ring ends.
  co_return bedrock::OkIfErrno(slept, ETIME);
}

// Whether SQLite may be opening the database `path` for a shared cache.
bool SharesCache(const char *absl_nullable path) {
  for (int i = 0;; ++i) {
    const char *key = sqlite3_uri_key(path, i);
    if (key == nullptr) return false;
    // SQLite goes by the last of several.
    if (std::string_view(key) == "cache" &&
        absl::NullSafeStringView(sqlite3_uri_parameter(path, key)) !=
            "private") {
      return true;
    }
  }
}

}  // namespace

class SqliteVfs::Calls {
 public:
  static int Open(sqlite3_vfs *absl_nonnull vfs, const char *absl_nullable path,
                  sqlite3_file *absl_nonnull file, int flags,
                  int *absl_nullable out_flags) {
    SqliteVfs &self = Self(vfs);
    // SQLite calls xClose only if this is set.
    file->pMethods = nullptr;
    // The names that SQLite hands over for a database have parameters.
    bool is_database = (flags & SQLITE_OPEN_MAIN_DB) != 0;
    // SQLite then has a mutex of all connections (SQLITE_MUTEX_STATIC_OPEN in
    // sqlite3BtreeOpen, SQLite 3.53.4) until this file is locked or closed.
    bool blocks = is_database && self.waits_.OnStack() && SharesCache(path);
    if (blocks) self.waits_.BlockFromNow();
    std::string_view mode_of;
    if ((flags & SQLITE_OPEN_URI) != 0) {
      // Null for a file without a name too.
      mode_of = absl::NullSafeStringView(sqlite3_uri_parameter(path, "modeof"));
    }
    CallersOwn own = {.working_directory = WorkingDirectory(),
                      .umask = self.umask_};
    SqliteOpened opened = self.waits_.Elsewhere([&] {
      return OpenForSqlite(absl::NullSafeStringView(path), mode_of, flags, own);
    });
    if (opened.code != SQLITE_OK) {
      if (blocks) self.waits_.AwaitAgain();
      return self.waits_.Failed(opened.code, opened.status,
                                absl::NullSafeStringView(path));
    }
    constexpr int kJournals =
        SQLITE_OPEN_WAL | SQLITE_OPEN_MAIN_JOURNAL | SQLITE_OPEN_SUPER_JOURNAL;
    SqliteFile::Options options = {
        .sync_directory =
            (flags & SQLITE_OPEN_CREATE) != 0 && (flags & kJournals) != 0,
        .safe_overwrite =
            !is_database || sqlite3_uri_boolean(path, "psow", 1) != 0,
        .blocks_until_locked = blocks,
        .only_read_index =
            is_database && sqlite3_uri_boolean(path, "readonly_shm", 0) != 0,
    };
    reinterpret_cast<OpenFile *>(file)->file =
        std::make_unique<SqliteFile>(
            self.waits_, std::move(opened.fd),
            std::string(absl::NullSafeStringView(path)), self.name_, options)
            .release();
    file->pMethods = &kMethods;
    if (out_flags != nullptr) *out_flags = opened.flags;
    return SQLITE_OK;
  }

  static int Delete(sqlite3_vfs *absl_nonnull vfs,
                    const char *absl_nonnull path, int sync_directory) {
    return Unix(vfs, [&](sqlite3_vfs *absl_nonnull unix) {
      return unix->xDelete(unix, path, sync_directory);
    });
  }
  static int Access(sqlite3_vfs *absl_nonnull vfs,
                    const char *absl_nonnull path, int flags,
                    int *absl_nonnull result) {
    return Unix(vfs, [&](sqlite3_vfs *absl_nonnull unix) {
      return unix->xAccess(unix, path, flags, result);
    });
  }
  static int FullPathname(sqlite3_vfs *absl_nonnull vfs,
                          const char *absl_nonnull path, int size,
                          char *absl_nonnull result) {
    SqliteWaits &waits = Self(vfs).waits_;
    // As for Open. SQLite calls it for the names of databases alone.
    bool blocks = waits.OnStack() && SharesCache(path);
    if (blocks) waits.BlockFromNow();
    std::string absolute = path;
    if (!absolute.starts_with('/')) {
      absolute = absl::StrCat(WorkingDirectory(), "/", absolute);
    }
    int code = Unix(vfs, [&](sqlite3_vfs *absl_nonnull unix) {
      return unix->xFullPathname(unix, absolute.c_str(), size, result);
    });
    if (blocks) waits.AwaitAgain();
    return code;
  }
  static int Randomness(sqlite3_vfs *absl_nonnull vfs, int size,
                        char *absl_nonnull result) {
    return Unix(vfs, [&](sqlite3_vfs *absl_nonnull unix) {
      return unix->xRandomness(unix, size, result);
    });
  }
  static int Sleep(sqlite3_vfs *absl_nonnull vfs, int microseconds) {
    bedrock::LogIfFailed(Self(vfs).waits_.Do(SleepFor, microseconds),
                         "a wait for a lock");
    return microseconds;
  }
  static int LastError(sqlite3_vfs *absl_nonnull vfs, int /*size*/,
                       char *absl_nullable /*text*/) {
    return Self(vfs).waits_.last_errno();
  }

 private:
  static SqliteVfs &Self(sqlite3_vfs *absl_nonnull vfs) {
    return *static_cast<SqliteVfs *>(vfs->pAppData);
  }
  // Has SQLite's own VFS do it, off the thread of the coroutines.
  template <typename Call>
  static int Unix(sqlite3_vfs *absl_nonnull vfs, const Call &call) {
    SqliteVfs &self = Self(vfs);
    return self.waits_.Elsewhere([&] { return call(&self.unix_); });
  }
};

absl::StatusOr<absl_nonnull std::unique_ptr<SqliteVfs>> SqliteVfs::Make(
    SqliteWaits &waits, mode_t umask) {
  // It also starts SQLite, if nothing has.
  sqlite3_vfs *unix = sqlite3_vfs_find("unix");
  if (unix == nullptr) {
    return bedrock::InternalErrorBuilder() << "SQLite has no VFS \"unix\"";
  }
  // Its first use reads /dev/urandom, holding a mutex of all connections.
  char random = 0;
  sqlite3_randomness(sizeof random, &random);
  std::unique_ptr<SqliteVfs> made(new SqliteVfs(waits, *unix, umask));
  if (sqlite3_vfs_register(&made->vfs_, /*makeDflt=*/0) != SQLITE_OK) {
    return bedrock::InternalErrorBuilder() << "SQLite took no VFS";
  }
  return made;
}

SqliteVfs::SqliteVfs(SqliteWaits &waits, sqlite3_vfs &unix, mode_t umask)
    : waits_(waits),
      unix_(unix),
      umask_(umask),
      name_(absl::StrCat("ringwork-",
                         absl::Hex(reinterpret_cast<uintptr_t>(this)))),
      vfs_(unix) {
  // The time and the extensions are SQLite's own. Those functions make no use
  // of the VFS that they are given.
  vfs_.iVersion = 2;  // Version 3 adds the unix VFS's table of system calls.
  vfs_.szOsFile = sizeof(OpenFile);
  vfs_.pNext = nullptr;
  vfs_.zName = name_.c_str();
  vfs_.pAppData = this;
  vfs_.xOpen = Calls::Open;
  vfs_.xDelete = Calls::Delete;
  vfs_.xAccess = Calls::Access;
  vfs_.xFullPathname = Calls::FullPathname;
  vfs_.xRandomness = Calls::Randomness;
  vfs_.xSleep = Calls::Sleep;
  vfs_.xGetLastError = Calls::LastError;
  vfs_.xSetSystemCall = nullptr;
  vfs_.xGetSystemCall = nullptr;
  vfs_.xNextSystemCall = nullptr;
}

SqliteVfs::~SqliteVfs() { sqlite3_vfs_unregister(&vfs_); }

}  // namespace co
