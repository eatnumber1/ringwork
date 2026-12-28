// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Reads of an SQLite database that do not block the thread of the coroutines.
//
//   absl::Status status = co_await co::ReadInMemory(
//       [&] { return Lookup(thread_database, id, target); },
//       [&] { return Lookup(pool_database, id, target); });
//
// Each call is a whole read transaction: SQLite ends one in which a read fails.
#ifndef RINGWORK_SQLITE_H_
#define RINGWORK_SQLITE_H_

#include "absl/status/status.h"

namespace co {

// What can still block a call: SQLite's index of the WAL is mapped memory, and
// a wait for a lock is SQLite's own, so its database has no busy timeout. The
// first read after a crash goes through the whole WAL: make it before serving.
//
// What its connection has to be, for ReadInMemory's sake:
// - `PRAGMA temp_store = MEMORY`: a temporary file is closed as the statement
//   ends, and the ring would read from a file that is gone, or from what has
//   its number since;
// - `PRAGMA mmap_size = 0`: a read of mapped memory waits for its page unseen;
// - `PRAGMA threads = 0`: a thread of SQLite's own is in no ReadInMemory, so it
//   waits for its pages, and the call for it.
// The last two are SQLite's defaults.
//
// To SQLite a page that is not in memory is an SQLITE_IOERR, which it also logs
// (SQLITE_CONFIG_LOG). Neither the log's reader nor the call may take that for
// a fault of the disk: a page that cannot be read is ReadInMemory's error, or
// that of its `blocking`.

// Has SQLite's unix VFS read files with ReadIfInMemory. Once, before any other
// use of SQLite: the table of system calls is the process's. Reads that are in
// no ReadInMemory wait as before. An error if SQLite has no such VFS, or one
// that does not read by pread(2).
absl::Status PrepareSqlite();

}  // namespace co

#endif  // RINGWORK_SQLITE_H_
