// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How SQLite's files are opened and made. All of these may block, but for
// WorkingDirectory.
#ifndef RINGWORK_SQLITE_OPEN_H_
#define RINGWORK_SQLITE_OPEN_H_

#include <sys/stat.h>
#include <sys/types.h>

#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"

namespace co {

// The umask of this thread, which stays as it is.
absl::StatusOr<mode_t> OwnUmask();

// open(2). A file that it makes has just the permissions `mode`, whatever the
// umask.
absl::StatusOr<bedrock::FileDescriptor> OpenWithMode(std::string_view path,
                                                     int flags, mode_t mode);

// Gives `file`, which belongs to the database `database`, the owner of that:
// root may have made it, and other users have the database. Others than root
// may not, and then it stays as it is.
void TakeOwner(const bedrock::FileDescriptor &file,
               const struct stat &database);

// That of this thread. If it is gone, which getcwd(3) says, one that is not
// there.
std::string WorkingDirectory();

// A path for a temporary file, which nobody is likely to have.
absl::StatusOr<std::string> TemporaryPath(std::string_view working_directory);

struct SqliteOpened {
  bedrock::FileDescriptor fd;
  // SQLITE_OK, or the error that `status` says more of.
  int code;
  absl::Status status;
  // As xOpen was given, but for a file that could not be opened to write.
  int flags;
};
// What the thread of the coroutines has, and another one may have otherwise.
struct CallersOwn {
  std::string working_directory;
  mode_t umask;
};
// What xOpen does. `path` is empty for a file without a name. A new database
// gets the permissions of the file `mode_of`, or if that is empty those that
// the umask leaves.
SqliteOpened OpenForSqlite(std::string_view path, std::string_view mode_of,
                           int flags, const CallersOwn &own);

// Opens /dev/null as each of the descriptors 0 to 2 that is closed, for good,
// as SQLite's own VFS does. So none of its files is one of them, which the
// program may write a message to.
absl::Status TakeStandardStreams();

// Syncs the directory of `path`, so that a name that is new or gone there stays
// so. Gives the errno of the fsync, or 0, also where the caller may not read the
// directory, as for SQLite, or the file system can't sync one. Not OK if the
// directory can't be opened otherwise: then no fsync ran.
absl::StatusOr<int> SyncDirectoryOf(std::string_view path);

}  // namespace co

#endif  // RINGWORK_SQLITE_OPEN_H_
