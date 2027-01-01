# SQLite for coroutines

`co::SqliteConnection` (`ringwork/sqlite.h`) is a connection of
[bedrock's SQLite library](https://github.com/eatnumber1/bedrock/blob/main/bedrock/sqlite.h)
whose waits do not hold up the thread:

```cpp
CO_ASSIGN_OR_RETURN(std::unique_ptr<SqliteConnection> database,
                    co_await SqliteConnection::Open({.path = path}));
CO_RETURN_IF_ERROR(
    co_await database->Use([&](SqliteCalls &db) -> Co<absl::Status> {
      CO_RETURN_IF_ERROR(co_await db.Transaction(
          [&](SqliteCalls &db) -> Co<absl::Status> {
            co_return co_await db.Exec("INSERT INTO t VALUES (1)");
          }));
      ++rows;
      co_return absl::OkStatus();
    }));
```

Other coroutines of the thread may run at a `co_await`, and nowhere else. The
`Use` has the connection from its beginning to its end, over every wait of its
body. So what the program keeps in memory along with the database, as `rows`
here, changes after the transaction is committed and before another `Use`
begins.

Each `co_await` of a call costs time, though nothing waits. Where that counts,
`Raw` makes several calls of
[bedrock's `Connection`](https://github.com/eatnumber1/bedrock/blob/main/bedrock/sqlite.h)
in one:

```cpp
co_await db.Raw([&](Connection &connection) { return Find(connection, id); });
```

Others may run at any of its queries, so what it calls uses no memory that they
change.

A transaction alone has a shorter way, whose body is such a function too:

```cpp
CO_ASSIGN_OR_RETURN(const Synced done,
                    co_await database->SyncedTransaction(
                        [&](Connection &db) { return MarkDirty(db, id); }));
NoteDurable(done, id);
```

`NoteDurable` changes what the program keeps in memory, and asks for a
`const Synced &`, so that nobody calls it before the commit. Only a commit makes
one (`ringwork/sqlite_commit.h`). `Transaction` gives a `Committed`, which a
power failure may still undo; a `Synced` says that this transaction and all
before it are on the disk. Both say so until the next `co_await`, and a lint of
bedrock (`bedrock-ends-at-pause`) refuses one that lives longer.

`co::BlockingSqliteConnection` (`ringwork/blocking_sqlite.h`) has the same two
on any `Connection` of bedrock's, with any VFS, and blocks the thread meanwhile.
It is for a database whose transactions are too short to be worth a stack. With
bedrock's `OneProgramDatabase` such a connection has no mapped file that could
block the thread at a page fault: the index of its log is in plain memory, for
all the connections of the one program that uses the database.

SQLite runs unchanged, on [a stack of its own](stack.md). It reaches files and
locks through [a VFS](https://sqlite.org/vfs.html), and ours
(`ringwork/sqlite_vfs.h`) asks the ring for each read, write and sync, and
awaits the locks of other connections. Nothing runs twice, and a `COMMIT` ends
when SQLite says that it has.

Any SQL and any journal mode works, and other programs may use the database at
the same time. As bedrock's library does, `Open` puts a file in WAL mode; for
another one, run `PRAGMA journal_mode=` afterwards.

## What still blocks the thread

- What the function given to `Raw` calls besides SQLite.
- A database that is named as `file:PATH?vfs=unix`, as that asks for SQLite's
  own VFS.
- [`PRAGMA threads`](https://sqlite.org/pragma.html#pragma_threads): the thread
  waits for SQLite's helpers.
- A [backup](https://sqlite.org/backup.html) from or to a connection that is not
  a `SqliteConnection`: its files are read and written as that one does it.
- [`PRAGMA temp_store_directory`](https://sqlite.org/pragma.html#pragma_temp_store_directory),
  as SQLite calls the VFS then with a mutex that all connections share.
- A destructor without a `Close` before it.

## What is different

- A file is not mapped into memory: `PRAGMA mmap_size` stays 0. A page fault
  would block the thread.
- `cache=shared` gives each connection a cache of its own. To share a database
  in memory between connections, name it `file:/NAME?vfs=memdb`.
- A failed sync is final for that open file: each later one fails too, so no
  later `COMMIT` says that it is durable. Linux tells of a lost write
  [only once](https://wiki.postgresql.org/wiki/Fsync_Errors), and SQLite's own
  VFS would then say OK. Close the connection and open the database again.
- [`SQLITE_FCNTL_EXTERNAL_READER`](https://sqlite.org/c3ref/c_fcntl_begin_atomic_write.html)
  tells of readers in the same program too.
- If a lock in the log's index fails for a reason that waiting does not help,
  such as `EIO`, the answer is `SQLITE_IOERR_SHMLOCK`. SQLite's own VFS says
  `SQLITE_BUSY` whatever the reason.

## What a program sees to

- It does not open one database with both this and SQLite's VFS "unix". That one
  has the locks of the process, and
  [they go](https://sqlite.org/howtocorrupt.html) once anything in the process
  closes the file.
- Each connection has 8 MiB of addresses for its stack, of which it uses what a
  query needs. `mlockall(MCL_FUTURE)` makes all of it real memory, unless it is
  given `MCL_ONFAULT` too.
