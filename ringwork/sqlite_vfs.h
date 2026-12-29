// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_VFS_H_
#define RINGWORK_SQLITE_VFS_H_

#include <sqlite3.h>
#include <sys/types.h>

#include <memory>
#include <string>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "ringwork/sqlite_waits.h"

namespace co {

// The file system of one SQLite connection (https://sqlite.org/vfs.html), whose
// calls wait as `waits` says. It is SQLite's for as long as it lives, by the
// name name(), and no connection uses it when it goes.
//
// Its files work with any other program's SQLite, and in this program with
// SQLite's own VFS "unix". But that one's locks are the process's: nothing here
// may close a file that a "unix" connection of this program has open, as that
// would drop them (https://sqlite.org/howtocorrupt.html, 2.2). So a program
// opens a database with one of the two.
class SqliteVfs {
 public:
  // `umask` holds for the databases that it makes.
  static absl::StatusOr<absl_nonnull std::unique_ptr<SqliteVfs>> Make(
      SqliteWaits &waits, mode_t umask);
  SqliteVfs(const SqliteVfs &) = delete;
  SqliteVfs &operator=(const SqliteVfs &) = delete;
  SqliteVfs(SqliteVfs &&) = delete;
  SqliteVfs &operator=(SqliteVfs &&) = delete;
  ~SqliteVfs();

  const std::string &name() const { return name_; }

 private:
  // The functions that SQLite calls.
  class Calls;

  SqliteVfs(SqliteWaits &waits, sqlite3_vfs &unix, mode_t umask);

  SqliteWaits &waits_;
  // SQLite's own, for what has nothing to do with waiting.
  sqlite3_vfs &unix_;
  const mode_t umask_;
  const std::string name_;
  sqlite3_vfs vfs_;
};

}  // namespace co

#endif  // RINGWORK_SQLITE_VFS_H_
