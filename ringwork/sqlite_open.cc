// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sqlite_open.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"

namespace co {
namespace {

// SQLITE_DEFAULT_FILE_PERMISSIONS of SQLite 3.53.4.
constexpr mode_t kDatabaseMode = 0644;
// Of files that are gone once they are closed, in findCreateFileMode of its
// os_unix.c.
constexpr mode_t kTemporaryMode = 0600;

// Another thread may have another working directory (unshare(2), CLONE_FS), as
// those of a BlockingPool do once the program has changed its own.
std::string PathIn(std::string_view working_directory, std::string_view path) {
  if (path.starts_with('/')) return std::string(path);
  return absl::StrCat(working_directory, "/", path);
}

// The directory for files without a name, in the order in which SQLite looks
// (https://sqlite.org/tempfiles.html, "Temporary File Storage Locations").
absl::StatusOr<std::string> TemporaryDirectory(
    std::string_view working_directory) {
  // PRAGMA temp_store_directory sets it, with this mutex
  // (SQLITE_MUTEX_STATIC_TEMPDIR in sqliteInt.h of SQLite 3.53.4).
  sqlite3_mutex *mutex = sqlite3_mutex_alloc(SQLITE_MUTEX_STATIC_VFS1);
  sqlite3_mutex_enter(mutex);
  std::string set(absl::NullSafeStringView(sqlite3_temp_directory));
  sqlite3_mutex_leave(mutex);
  // No other thread sets the environment.
  // NOLINTBEGIN(concurrency-mt-unsafe): as said
  std::vector<std::string_view> places = {
      set,
      absl::NullSafeStringView(getenv("SQLITE_TMPDIR")),
      absl::NullSafeStringView(getenv("TMPDIR")),
      "/var/tmp",
      "/usr/tmp",
      "/tmp",
      "."};
  // NOLINTEND(concurrency-mt-unsafe)
  for (std::string_view named : places) {
    if (named.empty()) continue;
    std::string place = PathIn(working_directory, named);
    absl::StatusOr<struct stat> stat = bedrock::syscalls::stat(place);
    if (stat.ok() && S_ISDIR(stat->st_mode) &&
        bedrock::syscalls::faccessat(bedrock::DirFd::kCwd, place, W_OK | X_OK,
                                     0)
            .ok()) {
      return place;
    }
  }
  return bedrock::NotFoundErrorBuilder() << "no directory for temporary files";
}

SqliteOpened Refused(int code, absl::Status status) {
  return {.fd = {}, .code = code, .status = std::move(status), .flags = 0};
}

// One that has no name any more once it is open. SQLite's own tries ten names,
// but each has 64 random bits.
SqliteOpened OpenTemporary(int flags, std::string_view working_directory) {
  absl::StatusOr<std::string> path = TemporaryPath(working_directory);
  if (!path.ok()) return Refused(SQLITE_IOERR_GETTEMPPATH, path.status());
  absl::StatusOr<bedrock::FileDescriptor> fd = OpenWithMode(
      *path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, kTemporaryMode);
  if (!fd.ok()) return Refused(SQLITE_CANTOPEN, fd.status());
  bedrock::LogIfFailed(bedrock::syscalls::unlink(*path),
                       "a temporary file of SQLite's stays behind");
  return {.fd = *std::move(fd),
          .code = SQLITE_OK,
          .status = absl::OkStatus(),
          .flags = flags};
}

// The database of the journal `path`. Empty if there is no telling: it ends in
// "-wal" or "-journal", unless a damaged journal names another one.
std::string_view DatabaseOf(std::string_view path) {
  size_t end = path.find_last_of("-.");
  bool known = end != std::string_view::npos && path[end] == '-';
  return known ? path.substr(0, end) : "";
}

bool IsNewJournal(int flags) {
  constexpr int kJournals =
      SQLITE_OPEN_WAL | SQLITE_OPEN_MAIN_JOURNAL | SQLITE_OPEN_SUPER_JOURNAL;
  return (flags & SQLITE_OPEN_CREATE) != 0 && (flags & kJournals) != 0;
}

// How open(2) is to open what SQLite calls `flags`.
int OpenFlags(int flags) {
  return O_NOFOLLOW |
         ((flags & SQLITE_OPEN_READWRITE) != 0 ? O_RDWR : O_RDONLY) |
         ((flags & SQLITE_OPEN_CREATE) != 0 ? O_CREAT : 0) |
         ((flags & SQLITE_OPEN_EXCLUSIVE) != 0 ? O_EXCL : 0);
}

// A new file gets the permissions of `model`, if there is one.
absl::StatusOr<bedrock::FileDescriptor> OpenLike(
    std::string_view path, int flags, const absl::StatusOr<struct stat> &model,
    mode_t umask) {
  if (model.ok()) {
    return OpenWithMode(path, OpenFlags(flags), model->st_mode & ACCESSPERMS);
  }
  if ((flags & SQLITE_OPEN_DELETEONCLOSE) != 0) {
    return OpenWithMode(path, OpenFlags(flags), kTemporaryMode);
  }
  // By the umask and not by OpenWithMode, as a directory may have default
  // permissions of its own (acl(5)), which go before both.
  mode_t before = bedrock::syscalls::umask(umask);
  absl::StatusOr<bedrock::FileDescriptor> fd =
      bedrock::syscalls::open(path, OpenFlags(flags), kDatabaseMode);
  bedrock::syscalls::umask(before);
  return fd;
}

// SQLite's xOpen of a file that refused to be opened by `flags`, with
// `refusal`: it tries to read it at least.
SqliteOpened OpenToRead(std::string_view path, int flags,
                        absl::Status refusal) {
  int error = bedrock::StatusToErrno(refusal);
  if (IsNewJournal(flags) && error == EACCES &&
      !bedrock::syscalls::faccessat(bedrock::DirFd::kCwd, path, F_OK, 0).ok()) {
    return Refused(SQLITE_READONLY_DIRECTORY, std::move(refusal));
  }
  if (error == EISDIR || (flags & SQLITE_OPEN_READWRITE) == 0) {
    return Refused(SQLITE_CANTOPEN, std::move(refusal));
  }
  flags &= ~(SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  flags |= SQLITE_OPEN_READONLY;
  absl::StatusOr<bedrock::FileDescriptor> fd =
      bedrock::syscalls::open(path, O_RDONLY | O_NOFOLLOW);
  if (!fd.ok()) return Refused(SQLITE_CANTOPEN, fd.status());
  return {.fd = *std::move(fd),
          .code = SQLITE_OK,
          .status = absl::OkStatus(),
          .flags = flags};
}

SqliteOpened OpenNamed(std::string_view path, std::string_view mode_of,
                       int flags, mode_t umask) {
  bool is_journal = (flags & (SQLITE_OPEN_WAL | SQLITE_OPEN_MAIN_JOURNAL)) != 0;
  std::string_view model = is_journal ? DatabaseOf(path) : mode_of;
  absl::StatusOr<struct stat> like = absl::NotFoundError("no model");
  if (!model.empty()) {
    like = bedrock::syscalls::stat(model);
    if (!like.ok()) return Refused(SQLITE_IOERR_FSTAT, like.status());
  }
  absl::StatusOr<bedrock::FileDescriptor> fd =
      OpenLike(path, flags, like, umask);
  SqliteOpened opened = fd.ok() ? SqliteOpened{.fd = *std::move(fd),
                                               .code = SQLITE_OK,
                                               .status = absl::OkStatus(),
                                               .flags = flags}
                                : OpenToRead(path, flags, fd.status());
  if (opened.code != SQLITE_OK) return opened;
  if (is_journal && like.ok()) TakeOwner(opened.fd, *like);
  if ((flags & SQLITE_OPEN_DELETEONCLOSE) != 0) {
    bedrock::LogIfFailed(bedrock::syscalls::unlink(path),
                         "a temporary file of SQLite's stays behind");
  }
  return opened;
}

}  // namespace

std::string WorkingDirectory() {
  absl::StatusOr<std::string> directory =
      bedrock::BlockOnPurpose("the names of directories in use are in memory",
                              [] { return bedrock::syscalls::getcwd(); });
  return directory.ok() ? *directory : "/proc/self/cwd-is-gone";
}

absl::StatusOr<std::string> TemporaryPath(std::string_view working_directory) {
  ASSIGN_OR_RETURN(std::string directory,
                   TemporaryDirectory(working_directory));
  uint64_t random = 0;
  sqlite3_randomness(sizeof random, &random);
  // SQLITE_TEMP_FILE_PREFIX of SQLite 3.53.4.
  return absl::StrCat(directory, "/etilqs_", absl::Hex(random));
}

absl::StatusOr<mode_t> OwnUmask() {
  ASSIGN_OR_RETURN(
      bedrock::FileDescriptor status,
      bedrock::syscalls::open("/proc/thread-self/status", O_RDONLY));
  // The umask is in the second line, after the thread's name of 16 bytes.
  constexpr size_t kEnough = 256;
  std::array<char, kEnough> buffer = {};
  ASSIGN_OR_RETURN(size_t size, bedrock::syscalls::read(status, buffer.data(),
                                                        buffer.size()));
  std::pair<std::string_view, std::string_view> parts = absl::StrSplit(
      std::string_view(buffer.data(), size), absl::MaxSplits("\nUmask:\t", 1));
  // "%#04o" in task_state of fs/proc/array.c (Linux 7.0).
  constexpr int kOctal = 8;
  if (!parts.second.empty()) {
    mode_t umask = 0;
    for (char digit : parts.second.substr(0, parts.second.find('\n'))) {
      umask = (umask * kOctal) + static_cast<mode_t>(digit - '0');
    }
    return umask;
  }
  return bedrock::InternalErrorBuilder() << "/proc shows no umask";
}

absl::StatusOr<bedrock::FileDescriptor> OpenWithMode(std::string_view path,
                                                     int flags, mode_t mode) {
  ASSIGN_OR_RETURN(bedrock::FileDescriptor fd,
                   bedrock::syscalls::open(path, flags, mode));
  if ((flags & O_CREAT) != 0) {
    ASSIGN_OR_RETURN(struct stat stat, bedrock::syscalls::fstat(fd));
    // An empty file is new, or as good as that.
    if (stat.st_size == 0 && (stat.st_mode & ACCESSPERMS) != mode) {
      // It works without, for its owner.
      bedrock::LogIfFailed(bedrock::syscalls::fchmod(fd, mode),
                           "the permissions of a new file of SQLite's");
    }
  }
  return fd;
}

void TakeOwner(const bedrock::FileDescriptor &file,
               const struct stat &database) {
  if (bedrock::syscalls::geteuid() != 0) return;
  bedrock::LogIfFailed(
      bedrock::syscalls::fchownat(file, "", database.st_uid, database.st_gid,
                                  AT_EMPTY_PATH),
      "the owner of a file of SQLite's");
}

SqliteOpened OpenForSqlite(std::string_view path, std::string_view mode_of,
                           int flags, const CallersOwn &own) {
  if (path.empty()) return OpenTemporary(flags, own.working_directory);
  std::string model;
  if (!mode_of.empty()) model = PathIn(own.working_directory, mode_of);
  return OpenNamed(path, model, flags, own.umask);
}

absl::Status TakeStandardStreams() {
  for (std::string_view stream :
       {"/proc/self/fd/0", "/proc/self/fd/1", "/proc/self/fd/2"}) {
    absl::Status there =
        bedrock::syscalls::faccessat(bedrock::DirFd::kCwd, stream, F_OK, 0);
    if (there.ok()) continue;
    // It gets the lowest number that is free.
    ASSIGN_OR_RETURN(bedrock::FileDescriptor nothing,
                     bedrock::syscalls::open("/dev/null", O_RDONLY));
    std::move(nothing).Leak();
  }
  return absl::OkStatus();
}

absl::Status SyncDirectoryOf(std::string_view path) {
  std::string_view directory = path.substr(0, path.rfind('/') + 1);
  absl::StatusOr<bedrock::FileDescriptor> fd =
      bedrock::syscalls::open(directory, O_RDONLY | O_DIRECTORY);
  if (!fd.ok()) {
    // SQLite's own goes on too.
    bedrock::LogIfFailed(fd, "the name of a new journal is not synced");
    return absl::OkStatus();
  }
  // Some file systems can't sync a directory.
  return bedrock::OkIfErrno(bedrock::syscalls::fsync(*fd), EINVAL);
}

}  // namespace co
