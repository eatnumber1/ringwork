// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// SQLite in coroutines, on a ring and a pool, beside SQLite with its own VFS.
//
// No proof: crux runs the real SQLite (dircachefs, tools/sqlite_proof), but not
// tried is that together with the switch of stacks, for which the proofs of
// co::Stack have a stand-in.
// Proofs (ringwork/proof) are there for the locks of the database file and of
// the index of its log, for the loops of sqlite_file and for its syncs.
#include "ringwork/sqlite.h"

#include <bits/types/struct_rusage.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sqlite3.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/string_view.h"
#include "bedrock/blocking.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "bedrock/subprocess.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_environment.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/syscalls_extra.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/blocking_sqlite.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/pool.h"
#include "ringwork/ring.h"
#include "ringwork/sqlite_commit.h"
#include "ringwork/status_macros.h"
#include "ringwork/testonly/sqlite_raw.h"
#include "ringwork/testonly/sqlite_rows.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::ConnectionFactory;
using ::bedrock::sqlite3::Durability;
using ::testing::Contains;
using ::testing::Each;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::IsNull;
using ::testing::MatchesRegex;
using ::testing::Optional;
using ::testing::ResultOf;

class SqliteTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(directory_, bedrock::syscalls::mkdtemp(absl::StrCat(
                                         ::testing::TempDir(), "/sq.XXXXXX")));
    ASSERT_OK_AND_ASSIGN(pool_, bedrock::BlockingPool::Create("pool"));
    blocking_ = std::make_unique<PoolIo>(*pool_, inbox_);
    ASSERT_OK_AND_ASSIGN(wake_, bedrock::syscalls::eventfd(0));
    ASSERT_OK_AND_ASSIGN(ring_, Ring::Create(32, *blocking_, wake_,
                                             [&] { inbox_.FinishAnswered(); }));
  }
  std::string Path(std::string_view name) const {
    return absl::StrCat(directory_, "/", name);
  }

  // make_unique makes it of a handle, as a Co does not move.
  class Running {
   public:
    Running(Io &io, Co<absl::Status>::Handle task)
        : request_(io, Co<absl::Status>(task)) {}
    Request<absl::Status> &request() { return request_; }

   private:
    Request<absl::Status> request_;
  };

  // Finish runs those side by side on this thread.
  void Add(Co<absl::Status> task) {
    requests_.push_back(std::make_unique<Running>(*ring_, task.Release()));
  }
  std::vector<absl::Status> Finish() {
    for (const auto &running : requests_) running->request().Start();
    std::vector<absl::Status> results;
    for (const auto &running : requests_) {
      const std::optional<absl::Status> &result = running->request().result();
      while (!result.has_value()) CHECK_OK(ring_->RunOnce());
      results.push_back(result.value_or(absl::OkStatus()));
    }
    requests_.clear();
    return results;
  }
  absl::Status RunOne(Co<absl::Status> task) {
    Add(Co<absl::Status>(task.Release()));
    return Finish().front();
  }

  std::string directory_;
  // SetUp makes these.
  absl_nullable std::unique_ptr<bedrock::BlockingPool> pool_;
  bedrock::FileDescriptor wake_;
  Inbox inbox_{[&] { CHECK_OK(bedrock::syscalls::eventfd_write(wake_, 1)); }};
  absl_nullable std::unique_ptr<PoolIo> blocking_;
  absl_nullable std::unique_ptr<Ring> ring_;
  std::vector<absl_nonnull std::unique_ptr<Running>> requests_;
};

// Uses about all that SQLite does with files, and notes every row.
absl::Status Workload(Connection &database, std::string_view mode,
                      const std::string &other,
                      std::vector<std::string> &rows) {
  auto all = [&](std::string_view sql) -> absl::Status {
    absl::StatusOr<std::vector<std::string>> got = Rows(database, sql);
    if (!got.ok()) {
      rows.push_back(absl::StrCat(sql, ": ", got.status().ToString()));
      return absl::OkStatus();
    }
    rows.push_back(absl::StrCat(sql, ":"));
    rows.insert(rows.end(), got->begin(), got->end());
    return absl::OkStatus();
  };
  RETURN_IF_ERROR(all(absl::StrCat("PRAGMA journal_mode=", mode)));
  RETURN_IF_ERROR(all(absl::StrCat("ATTACH '", other, "' AS other")));
  for (std::string_view sql : {
           "PRAGMA temp_store=FILE",
           "PRAGMA cache_size=10",
           "PRAGMA synchronous=FULL",
           "CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT, c BLOB)",
           "CREATE TABLE other.u(a, b)",
           "CREATE TABLE log(what)",
           R"(CREATE TRIGGER g AFTER DELETE ON t
              BEGIN INSERT INTO log VALUES(old.a); END)",
           // Spills out of the small cache, into the files.
           R"(WITH RECURSIVE n(i) AS
                  (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<3000)
              INSERT INTO t SELECT i, 'row ' || i, zeroblob(i%500) FROM n)",
           "CREATE INDEX i ON t(b DESC)",
           "BEGIN",
           "UPDATE t SET b = b || '!' WHERE a % 3 = 0",
           "SAVEPOINT s",
           "DELETE FROM t WHERE a % 2 = 0",
           "SELECT count(*), max(b) FROM t",
           "ROLLBACK TO s",
           "DELETE FROM t WHERE a > 2990",
           "INSERT INTO other.u SELECT a, b FROM t WHERE a < 20",
           "COMMIT",
           "BEGIN",
           "DELETE FROM t",
           "ROLLBACK",
           // A temporary file, for the sort.
           R"(SELECT a, b, length(c) FROM t ORDER BY substr(b, -2), a
              LIMIT 20 OFFSET 1500)",
           "CREATE TEMP TABLE w AS SELECT * FROM t",
           "SELECT count(*), sum(length(c)) FROM temp.w",
           "INSERT INTO t VALUES(1, 'taken', NULL)",
           "PRAGMA wal_checkpoint(TRUNCATE)",
           "PRAGMA auto_vacuum=INCREMENTAL",
           "VACUUM",
           "PRAGMA mmap_size",
           "SELECT * FROM log",
           "SELECT * FROM other.u",
           "PRAGMA integrity_check",
           "PRAGMA page_count",
           "PRAGMA journal_mode",
       }) {
    RETURN_IF_ERROR(all(sql));
  }
  return absl::OkStatus();
}

Co<absl::Status> OpenAndRun(
    std::string path, absl::FunctionRef<absl::Status(Connection &)> body) {
  CO_ASSIGN_OR_RETURN(std::unique_ptr<SqliteConnection> database,
                      co_await SqliteConnection::Open({.path = path}));
  CO_RETURN_IF_ERROR(co_await UseRaw(*database, body));
  co_return co_await database->Close();
}

class SqliteWorkloadTest
    : public SqliteTest,
      public ::testing::WithParamInterface<std::string_view> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SqliteWorkloadTest, AnswersAsWithSqlitesOwnFiles) {
  std::vector<std::string> wanted;
  {
    ASSERT_OK_AND_ASSIGN(Connection database,
                         ConnectionFactory{.path = Path("wanted")}.Open());
    ASSERT_THAT(Workload(database, GetParam(), Path("wanted2"), wanted),
                IsOk());
    ASSERT_THAT(database.Close(), IsOk());
  }
  std::vector<std::string> got;
  ASSERT_THAT(RunOne(OpenAndRun(Path("got"),
                                [&](Connection &database) {
                                  return Workload(database, GetParam(),
                                                  Path("got2"), got);
                                })),
              IsOk());
  for (std::string &line : wanted) {
    absl::StrReplaceAll({{"wanted2", "got2"}}, &line);
  }
  EXPECT_THAT(got, ElementsAreArray(wanted));
  // SQLite's own reads what ours has written. Without a journal the rollbacks
  // have damaged both alike.
  ASSERT_OK_AND_ASSIGN(Connection theirs,
                       ConnectionFactory{.path = Path("wanted")}.Open());
  ASSERT_OK_AND_ASSIGN(Connection ours,
                       ConnectionFactory{.path = Path("got")}.Open());
  ASSERT_OK_AND_ASSIGN(std::vector<std::string> damage,
                       Rows(theirs, "PRAGMA integrity_check"));
  EXPECT_THAT(Rows(ours, "PRAGMA integrity_check"),
              IsOkAndHolds(ElementsAreArray(damage)));
}

// NOLINTNEXTLINE(modernize-type-traits): in the macro.
INSTANTIATE_TEST_SUITE_P(Modes, SqliteWorkloadTest,
                         ::testing::Values("DELETE", "TRUNCATE", "PERSIST",
                                           "MEMORY", "WAL", "OFF"),
                         [](const auto &mode) {
                           return std::string(mode.param);
                         });

Co<absl::Status> Count(std::string path, int times) {
  ConnectionFactory factory = {
      .path = absl::StrCat("file:", path, "?cache=shared")};
  factory.flags |= SQLITE_OPEN_URI;
  CO_ASSIGN_OR_RETURN(std::unique_ptr<SqliteConnection> database,
                      co_await SqliteConnection::Open(factory));
  CO_RETURN_IF_ERROR(co_await UseRaw(*database, [&](Connection &connection) {
    // Longer than all of them take.
    return connection.ExecScript("PRAGMA busy_timeout=60000");
  }));
  for (int i = 0; i < times; ++i) {
    CO_RETURN_IF_ERROR(co_await UseRaw(*database, [&](Connection &connection) {
      return connection.Transaction(
          [&]() -> absl::Status {
            ASSIGN_OR_RETURN(std::vector<std::string> rows,
                             Rows(connection, "SELECT n FROM c"));
            return connection.Exec(
                absl::StrCat("UPDATE c SET n = ", rows.at(0), " + 1"));
          },
          bedrock::sqlite3::Durability::kSync);
    }));
  }
  co_return co_await database->Close();
}

// Each waits for the locks of the others, on the one thread. SQLite has a mutex
// of all connections while it opens one that may share its cache: were it to
// wait then, this thread would wait for itself.
TEST_F(SqliteTest, ConnectionsOnOneThreadLockEachOtherOut) {
  ASSERT_THAT(RunOne(OpenAndRun(Path("count"),
                                [](Connection &database) {
                                  return database.ExecScript(
                                      "CREATE TABLE c(n); "
                                      "INSERT INTO c VALUES(0)");
                                })),
              IsOk());
  constexpr int kConnections = 8;
  constexpr int kTimes = 25;
  for (int i = 0; i < kConnections; ++i) Add(Count(Path("count"), kTimes));
  EXPECT_THAT(Finish(), Each(IsOk()));
  ASSERT_OK_AND_ASSIGN(Connection database,
                       ConnectionFactory{.path = Path("count")}.Open());
  EXPECT_THAT(Rows(database, "SELECT n FROM c"),
              IsOkAndHolds(ElementsAreArray({"200"})));
}

Co<absl::Status> OpenInto(
    absl_nullable std::unique_ptr<SqliteConnection> &database,
    ConnectionFactory factory) {
  CO_ASSIGN_OR_RETURN(database, co_await SqliteConnection::Open(factory));
  co_return absl::OkStatus();
}

// How many page faults this thread takes as it writes to each page of the index
// of the log what is there.
int64_t FaultsOfTheIndex(Connection &connection) {
  sqlite3_file *file = nullptr;
  sqlite3_file_control(connection.Get(), "main", SQLITE_FCNTL_FILE_POINTER,
                       static_cast<void *>(&file));
  // SQLite's size of a region: WALINDEX_PGSZ. This is the first one.
  constexpr int kSize = 32768;
  volatile void *region = nullptr;
  EXPECT_THAT(file->pMethods->xShmMap(file, 0, kSize, 0, &region),
              Eq(SQLITE_OK));
  std::span<volatile std::byte> memory = bedrock::SpanOf(
      static_cast<std::byte *>(const_cast<void *>(region)), kSize);
  constexpr size_t kPage = 4096;
  // The faults of a sanitizer's own memory come here.
  for (size_t at = 0; at < memory.size(); at += kPage) {
    static_cast<void>(memory[at]);
  }
  struct rusage before = {};
  getrusage(RUSAGE_THREAD, &before);
  for (size_t at = 0; at < memory.size(); at += kPage) {
    std::byte there = memory[at];
    memory[at] = there;
  }
  struct rusage after = {};
  getrusage(RUSAGE_THREAD, &after);
  return after.ru_minflt - before.ru_minflt;
}

// SQLite writes to the index as to any memory. At a fault ext4 notes the time
// of the change in its journal, and that can wait for the disk.
TEST_F(SqliteTest, NoUseOfTheIndexOfTheLogTakesAPageFault) {
  auto make = [](Connection &connection) {
    return connection.Exec("CREATE TABLE t(a)");
  };
  ASSERT_THAT(RunOne(OpenAndRun(Path("index"), make)), IsOk());
  auto read = [](Connection &connection) {
    return Rows(connection, "SELECT a FROM t").status();
  };
  // One makes the index, and the other finds it.
  std::unique_ptr<SqliteConnection> first;
  std::unique_ptr<SqliteConnection> second;
  for (auto *database : {&first, &second}) {
    ASSERT_THAT(RunOne(OpenInto(*database, {.path = Path("index")})), IsOk());
    ASSERT_THAT(RunOne(UseRaw(**database, read)), IsOk());
  }
  // An fsync of any file takes along what ext4 has to write before its journal.
  ASSERT_OK_AND_ASSIGN(
      bedrock::FileDescriptor other,
      bedrock::syscalls::open(Path("other"), O_WRONLY | O_CREAT, DEFFILEMODE));
  ASSERT_THAT(bedrock::syscalls::fsync(other), IsOk());
  for (auto *database : {&first, &second}) {
    auto use = [](Connection &connection) {
      EXPECT_THAT(FaultsOfTheIndex(connection), Eq(0));
      return absl::OkStatus();
    };
    EXPECT_THAT(RunOne(UseRaw(**database, use)), IsOk());
    EXPECT_THAT(RunOne((*database)->Close()), IsOk());
  }
}

// Another program on the same database, with SQLite's own files.
class NeighbourTest : public SqliteWorkloadTest {
 protected:
  void SetUp() override {
    SqliteWorkloadTest::SetUp();
    ASSERT_THAT(bedrock::syscalls::mknodat(bedrock::DirFd::kCwd, Path("fifo"),
                                           S_IFIFO | S_IRUSR | S_IWUSR, 0),
                IsOk());
    ASSERT_THAT(RunOne(OpenInto(ours_, {.path = Path("shared")})), IsOk());
    ASSERT_THAT(Ours(absl::StrCat("PRAGMA journal_mode=", GetParam())), IsOk());
    ASSERT_THAT(Ours("CREATE TABLE t(a)"), IsOkAndHolds(""));
    ASSERT_THAT(Ours("INSERT INTO t VALUES('ours')"), IsOkAndHolds(""));
  }
  void TearDown() override { EXPECT_THAT(RunOne(ours_->Close()), IsOk()); }

  // What our connection answers.
  absl::StatusOr<std::string> Ours(std::string_view sql) {
    std::vector<std::string> answer;
    RETURN_IF_ERROR(
        RunOne(UseRaw(*ours_, [&](Connection &connection) -> absl::Status {
          ASSIGN_OR_RETURN(std::vector<std::string> rows,
                           Rows(connection, sql));
          answer.insert(answer.end(), rows.begin(), rows.end());
          return absl::OkStatus();
        })));
    return absl::StrJoin(answer, ",");
  }

  // What the other program answers to `steps`, a line for each. `meanwhile` is
  // called after each, with all so far.
  absl::StatusOr<std::string> Theirs(
      const std::vector<std::string> &steps,
      absl::FunctionRef<void(std::string_view)> meanwhile =
          [](std::string_view) {}) {
    std::vector<std::string> arguments = {NEIGHBOUR, Path("shared")};
    arguments.insert(arguments.end(), steps.begin(), steps.end());
    std::string so_far;
    auto on_output = [&](std::string_view piece) {
      so_far.append(piece);
      meanwhile(so_far);
    };
    ASSIGN_OR_RETURN(
        bedrock::ProgramRun run,
        bedrock::RunProgram(NEIGHBOUR, arguments, bedrock::Capture::kStdout,
                            {.on_output = on_output}));
    EXPECT_THAT(run.wait_status, Eq(0));
    return run.output;
  }

  // Ends a `wait:` of the other program.
  void LetThemGoOn() {
    EXPECT_THAT(bedrock::syscalls::open(Path("fifo"), O_WRONLY).status(),
                IsOk());
  }

 private:
  // SetUp makes it.
  absl_nullable std::unique_ptr<SqliteConnection> ours_;
};

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(NeighbourTest, WritersWaitForEachOther) {
  ASSERT_THAT(Ours("BEGIN IMMEDIATE"), IsOk());
  ASSERT_THAT(Ours("INSERT INTO t VALUES('late')"), IsOk());
  EXPECT_THAT(
      Theirs({"INSERT INTO t VALUES('theirs')", "SELECT count(*) FROM t"}),
      IsOkAndHolds(MatchesRegex(".*locked.*\n1\n")));
  ASSERT_THAT(Ours("COMMIT"), IsOk());
  EXPECT_THAT(
      Theirs({"INSERT INTO t VALUES('theirs')", "SELECT count(*) FROM t"}),
      IsOkAndHolds("done\n3\n"));
  EXPECT_THAT(Ours("SELECT a FROM t"), IsOkAndHolds("ours,late,theirs"));

  EXPECT_THAT(Theirs({"BEGIN IMMEDIATE", "INSERT INTO t VALUES('theirs')",
                      absl::StrCat("wait:", Path("fifo")), "COMMIT"},
                     [&](std::string_view so_far) {
                       if (so_far != "done\ndone\n") return;
                       EXPECT_THAT(Ours("INSERT INTO t VALUES('later')"),
                                   StatusIs(absl::StatusCode::kUnavailable));
                       EXPECT_THAT(Ours("SELECT a FROM t"),
                                   IsOkAndHolds("ours,late,theirs"));
                       LetThemGoOn();
                     }),
              IsOkAndHolds("done\ndone\ndone\n"));
  EXPECT_THAT(Ours("SELECT a FROM t"), IsOkAndHolds("ours,late,theirs,theirs"));
}

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(NeighbourTest, LeavesOurReaderWhatItReads) {
  ASSERT_THAT(Ours("BEGIN"), IsOk());
  EXPECT_THAT(Ours("SELECT a FROM t"), IsOkAndHolds("ours"));
  // Without a log, a writer has to wait for readers. With one, the log can't
  // begin again: the first column says so.
  EXPECT_THAT(Theirs({"INSERT INTO t VALUES('theirs')",
                      "PRAGMA wal_checkpoint(TRUNCATE)"}),
              IsOkAndHolds(MatchesRegex(
                  GetParam() == "WAL" ? "done\n1\n" : ".*locked.*\n.*\n")));
  EXPECT_THAT(Ours("SELECT a FROM t"), IsOkAndHolds("ours"));
  ASSERT_THAT(Ours("COMMIT"), IsOk());
  EXPECT_THAT(Ours("SELECT count(*) FROM t"),
              IsOkAndHolds(GetParam() == "WAL" ? "2" : "1"));
}

// NOLINTNEXTLINE(modernize-type-traits): in the macro.
INSTANTIATE_TEST_SUITE_P(Modes, NeighbourTest,
                         ::testing::Values("DELETE", "WAL"),
                         [](const auto &mode) {
                           return std::string(mode.param);
                         });

// Lets the other coroutines of the thread run.
Co<absl::Status> LetOthersRun() {
  co_return (co_await Blocking([] { return 0; })).status();
}

// Has the connection for a while, over a write to the disk and another wait.
Co<absl::Status> Insert(SqliteConnection &database, std::string_view value,
                        std::vector<std::string> &steps) {
  // It outlives its coroutine, which is awaited here.
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines): so
  co_return co_await database.Use([&](SqliteCalls &db) -> Co<absl::Status> {
    steps.emplace_back(value);
    CO_RETURN_IF_ERROR(
        co_await db.Exec(absl::StrCat("INSERT INTO t VALUES('", value, "')")));
    CO_RETURN_IF_ERROR(co_await LetOthersRun());
    steps.emplace_back("end");
    co_return absl::OkStatus();
  });
}

TEST_F(SqliteTest, ACancelledRunIsWholeOrDoesNotBegin) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("cancelled")})), IsOk());
  ASSERT_THAT(RunOne(UseRaw(*database,
                            [](Connection &connection) {
                              return connection.Exec("CREATE TABLE t(a)");
                            })),
              IsOk());

  std::vector<std::string> steps;
  Request<absl::Status> first(*ring_, Insert(*database, "1", steps));
  Request<absl::Status> second(*ring_, Insert(*database, "2", steps));
  first.Start();
  second.Start();
  ASSERT_THAT(steps, ElementsAreArray({"1"}));
  ASSERT_THAT(first.result(), Eq(std::nullopt));
  first.Cancel();
  second.Cancel();
  while (!first.result().has_value() || !second.result().has_value()) {
    ASSERT_THAT(ring_->RunOnce(), IsOk());
  }
  EXPECT_THAT(first.result(), Optional(IsOk()));
  EXPECT_THAT(second.result(),
              Optional(ResultOf(bedrock::StatusToErrno, Eq(ECANCELED))));
  EXPECT_THAT(steps, ElementsAreArray({"1", "end"}));
  EXPECT_THAT(RunOne(UseRaw(*database,
                            [](Connection &connection) {
                              EXPECT_THAT(
                                  Rows(connection, "SELECT a FROM t"),
                                  IsOkAndHolds(ElementsAreArray({"1"})));
                              return absl::OkStatus();
                            })),
              IsOk());
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

Co<absl::Status> MakeTable(SqliteConnection &database) {
  co_return co_await UseRaw(database, [](Connection &connection) {
    return connection.Exec("CREATE TABLE t(a, b)");
  });
}

// Each lambda here outlives its coroutine:
// a Co is awaited in the expression that calls it.
// NOLINTBEGIN(cppcoreguidelines-avoid-capturing-lambda-coroutines): as said

// Adds a row in two halves, with a wait between them, and then notes it.
Co<absl::Status> InsertHalves(SqliteConnection &database, int number,
                              std::vector<int> &noted) {
  co_return co_await database.Use([&](SqliteCalls &db) -> Co<absl::Status> {
    CO_RETURN_IF_ERROR(co_await db.Transaction(
        [&](SqliteCalls &inner) -> Co<absl::Status> {
          CO_ASSIGN_OR_RETURN(
              SqliteStatement insert,
              co_await inner.Prepared("INSERT INTO t VALUES(?, NULL)"));
          CO_RETURN_IF_ERROR(insert.BindAll(number));
          CO_RETURN_IF_ERROR(co_await insert.ExecuteOnce());
          CO_RETURN_IF_ERROR(co_await LetOthersRun());
          co_return co_await inner.Exec("UPDATE t SET b=a WHERE b IS NULL");
        },
        bedrock::sqlite3::Durability::kSync));
    CO_RETURN_IF_ERROR(co_await LetOthersRun());
    noted.push_back(number);
    co_return absl::OkStatus();
  });
}

// Reads all, a row at a time, and what the others have noted by then.
Co<absl::Status> ReadHalves(SqliteConnection &database,
                            const std::vector<int> &noted,
                            std::vector<size_t> &sizes) {
  co_return co_await database.Use([&](SqliteCalls &db) -> Co<absl::Status> {
    co_return co_await db.ReadTransaction(
        [&](SqliteCalls &inner) -> Co<absl::Status> {
          CO_ASSIGN_OR_RETURN(
              SqliteStatement select,
              co_await inner.Prepared("SELECT a, b FROM t ORDER BY rowid"));
          std::vector<int> rows;
          while (true) {
            CO_ASSIGN_OR_RETURN(bool has_row, co_await select.Step());
            if (!has_row) break;
            EXPECT_FALSE(select.ColumnIsNull(1));
            EXPECT_THAT(select.ColumnInRange<int>(1),
                        IsOkAndHolds(select.Column<int>(0)));
            rows.push_back(select.Column<int>(0));
            CO_RETURN_IF_ERROR(co_await LetOthersRun());
          }
          EXPECT_THAT(rows, ElementsAreArray(noted));
          sizes.push_back(rows.size());
          co_return absl::OkStatus();
        });
  });
}

// What a Use changes besides the database changes with it, though others run at
// each of its waits.
TEST_F(SqliteTest, AUseIsWholeForTheOthers) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("whole")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  constexpr int kTimes = 10;
  std::vector<int> noted;
  std::vector<size_t> sizes;
  for (int i = 0; i < kTimes; ++i) {
    Add(InsertHalves(*database, i, noted));
    Add(ReadHalves(*database, noted, sizes));
  }
  EXPECT_THAT(Finish(), Each(IsOk()));
  EXPECT_THAT(sizes, Contains(kTimes));
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

Co<absl::Status> KeepOnlyTheOuter(SqliteConnection &database) {
  co_return co_await database.Use([](SqliteCalls &db) -> Co<absl::Status> {
    absl::Status undone =
        co_await db.Transaction([](SqliteCalls &inner) -> Co<absl::Status> {
          CO_RETURN_IF_ERROR(
              co_await inner.Exec("INSERT INTO t VALUES('undone', 1)"));
          co_return absl::AbortedError("undo it");
        });
    EXPECT_THAT(undone, StatusIs(absl::StatusCode::kAborted));
    co_return co_await db.Transaction(
        [](SqliteCalls &outer) -> Co<absl::Status> {
          CO_RETURN_IF_ERROR(
              co_await outer.Exec("INSERT INTO t VALUES('outer', 1)"));
          absl::Status inner_status = co_await outer.Transaction(
              [](SqliteCalls &inner) -> Co<absl::Status> {
                CO_RETURN_IF_ERROR(
                    co_await inner.Exec("INSERT INTO t VALUES('inner', 1)"));
                co_return absl::AbortedError("undo this one");
              });
          EXPECT_THAT(inner_status, StatusIs(absl::StatusCode::kAborted));
          co_return co_await outer.Exec("INSERT INTO t VALUES('after', 1)");
        });
  });
}

TEST_F(SqliteTest, ABodyThatFailsLeavesNothing) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("undone")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  EXPECT_THAT(RunOne(KeepOnlyTheOuter(*database)), IsOk());
  EXPECT_THAT(
      RunOne(UseRaw(*database,
                    [](Connection &connection) {
                      EXPECT_THAT(
                          Rows(connection, "SELECT a FROM t"),
                          IsOkAndHolds(ElementsAreArray({"outer", "after"})));
                      return absl::OkStatus();
                    })),
      IsOk());
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

Co<absl::Status> CallTwoAtOnce(SqliteConnection &database) {
  co_return co_await database.Use([](SqliteCalls &db) -> Co<absl::Status> {
    CO_RETURN_IF_ERROR(co_await db.ExecScript("PRAGMA synchronous=FULL"));
    auto [first, second] =
        co_await WhenAll(db.Exec("INSERT INTO t VALUES(1, 1)"),
                         db.Exec("INSERT INTO t VALUES(2, 2)"));
    EXPECT_THAT(first, IsOk());
    EXPECT_THAT(second, StatusIs(absl::StatusCode::kFailedPrecondition));
    co_return co_await db.Transaction(
        [&](SqliteCalls &inner) -> Co<absl::Status> {
          EXPECT_THAT(co_await db.Exec("INSERT INTO t VALUES(3, 3)"),
                      StatusIs(absl::StatusCode::kFailedPrecondition));
          co_return co_await inner.Exec("INSERT INTO t VALUES(4, 4)");
        });
  });
}

// SQLite would be called while it is in the middle of another call.
TEST_F(SqliteTest, TwoCallsAtOnceAreRefused) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("two")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  EXPECT_THAT(RunOne(CallTwoAtOnce(*database)), IsOk());
  EXPECT_THAT(RunOne(UseRaw(*database,
                            [](Connection &connection) {
                              EXPECT_THAT(
                                  Rows(connection, "SELECT a FROM t"),
                                  IsOkAndHolds(ElementsAreArray({"1", "4"})));
                              return absl::OkStatus();
                            })),
              IsOk());
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

Co<absl::Status> LeaveARead(SqliteConnection &database) {
  co_return co_await database.Use([](SqliteCalls &db) -> Co<absl::Status> {
    CO_ASSIGN_OR_RETURN(SqliteStatement select,
                        co_await db.Prepared("SELECT a FROM t WHERE b=?"));
    EXPECT_THAT((co_await db.Prepared("SELECT no_column FROM t")).status(),
                StatusIs(absl::StatusCode::kInternal));
    std::vector<uint8_t> secret = {1, 2};
    CO_RETURN_IF_ERROR(select.BindSecret(1, secret));
    EXPECT_THAT(co_await select.Step(), IsOkAndHolds(true));
    auto checkpoint = [](Connection &connection) {
      return connection.Checkpoint();
    };
    EXPECT_THAT(co_await db.Raw(checkpoint),
                StatusIs(absl::StatusCode::kUnavailable));
    CO_RETURN_IF_ERROR(co_await select.Reset());
    CO_RETURN_IF_ERROR(select.Bind(1, 0));
    EXPECT_THAT(co_await select.Step(), IsOkAndHolds(false));
    co_return co_await db.Raw(checkpoint);
  });
}

TEST_F(SqliteTest, AStatementReadsUntilItIsReset) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("reset")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  ASSERT_THAT(RunOne(UseRaw(*database,
                            [](Connection &connection) {
                              return connection.ExecScript(
                                  "INSERT INTO t VALUES(1, x'0102');"
                                  "INSERT INTO t VALUES(2, x'0102')");
                            })),
              IsOk());
  EXPECT_THAT(RunOne(LeaveARead(*database)), IsOk());
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

Co<absl::Status> InsertDurably(SqliteConnection &database,
                               std::vector<int> &ended) {
  co_return co_await database.Use([&](SqliteCalls &db) -> Co<absl::Status> {
    co_return co_await db.Transaction(
        [&](SqliteCalls &inner) -> Co<absl::Status> {
          CO_RETURN_IF_ERROR(co_await inner.Exec("INSERT INTO t VALUES(1, 1)"));
          ended.push_back(1);
          co_return absl::OkStatus();
        },
        bedrock::sqlite3::Durability::kSync);
  });
}

TEST_F(SqliteTest, OthersRunWhileATransactionIsCommitted) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("commit")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  std::vector<int> ended;
  Request<absl::Status> request(*ring_, InsertDurably(*database, ended));
  request.Start();
  while (ended.empty()) ASSERT_THAT(ring_->RunOnce(), IsOk());
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  while (!request.result().has_value()) ASSERT_THAT(ring_->RunOnce(), IsOk());
  EXPECT_THAT(request.result(), Optional(IsOk()));
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

// NOLINTEND(cppcoreguidelines-avoid-capturing-lambda-coroutines): as said

// Nobody but a commit makes a token, and nobody keeps one.
template <typename Token>
constexpr bool kOnlyMoves =
    !std::is_default_constructible_v<Token> && !std::is_aggregate_v<Token> &&
    !std::is_trivially_copyable_v<Token> &&
    !std::is_copy_constructible_v<Token> && !std::is_copy_assignable_v<Token> &&
    !std::is_move_assignable_v<Token> && std::is_move_constructible_v<Token> &&
    !requires { new Token(std::declval<Token>()); };
static_assert(kOnlyMoves<Committed> && kOnlyMoves<Synced>);
static_assert(std::is_convertible_v<const Synced &, const Committed &>);
static_assert(!std::is_constructible_v<Synced, Committed>);

absl::Status InsertOne(Connection &connection) {
  return connection.Exec("INSERT INTO t VALUES(1, 1)");
}

template <typename Database>
Co<absl::Status> InsertOnce(Database &database, bool synced) {
  if (synced) {
    co_return (co_await database.SyncedTransaction(InsertOne)).status();
  }
  co_return (co_await database.Transaction(InsertOne)).status();
}

// Commits each way, and notes after each whether SQLite knows of a commit that
// is not synced: a commit that syncs does not tell it, and a sync apart does.
Co<absl::Status> CommitEachWay(SqliteConnection &database,
                               std::vector<bool> &unsynced) {
  auto note = [&](Connection &connection) -> absl::Status {
    ASSIGN_OR_RETURN(bool any, connection.CommittedSinceDurable());
    unsynced.push_back(any);
    return absl::OkStatus();
  };
  auto nothing = [](Connection &) { return absl::OkStatus(); };
  CO_RETURN_IF_ERROR((co_await database.Transaction(InsertOne)).status());
  CO_RETURN_IF_ERROR(co_await UseRaw(database, note));
  CO_RETURN_IF_ERROR((co_await database.SyncedTransaction(nothing)).status());
  CO_RETURN_IF_ERROR(co_await UseRaw(database, note));
  CO_RETURN_IF_ERROR((co_await database.SyncedTransaction(InsertOne)).status());
  CO_RETURN_IF_ERROR(co_await UseRaw(database, note));
  auto fail = [](Connection &connection) -> absl::Status {
    RETURN_IF_ERROR(InsertOne(connection));
    return bedrock::FailedPreconditionErrorBuilder() << "undo it";
  };
  EXPECT_THAT((co_await database.Transaction(fail)).status(),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT((co_await database.SyncedTransaction(fail)).status(),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  CO_RETURN_IF_ERROR(co_await UseRaw(database, [](Connection &connection) {
    // Together these leave the journal open after a transaction.
    return connection.ExecScript(
        "PRAGMA journal_mode=PERSIST; PRAGMA locking_mode=EXCLUSIVE");
  }));
  // Without a log, and with a journal that is closed and then open.
  EXPECT_THAT((co_await database.SyncedTransaction(InsertOne)).status(),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  CO_RETURN_IF_ERROR((co_await database.Transaction(InsertOne)).status());
  EXPECT_THAT((co_await database.SyncedTransaction(InsertOne)).status(),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  co_return co_await UseRaw(database, [](Connection &connection) {
    EXPECT_THAT(Rows(connection, "SELECT a FROM t"),
                IsOkAndHolds(ElementsAreArray({"1", "1", "1"})));
    return absl::OkStatus();
  });
}

// SQLite syncs nothing for a transaction that writes nothing, though one before
// it may not be on the disk yet.
TEST_F(SqliteTest, ASyncedTransactionSyncsWhatIsCommittedBeforeIt) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("tokens")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  std::vector<bool> unsynced;
  EXPECT_THAT(RunOne(CommitEachWay(*database, unsynced)), IsOk());
  // The last one's own commit has synced it: no second sync.
  EXPECT_THAT(unsynced, ElementsAreArray({true, false, true}));
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

// Its end commits nothing, so there is no token for it, and nothing of it is in
// the other one.
TEST_F(SqliteTest, ATransactionInsideOfAnotherIsRefused) {
  ASSERT_OK_AND_ASSIGN(Connection connection,
                       ConnectionFactory{.path = Path("nested")}.Open());
  ASSERT_THAT(connection.Exec("CREATE TABLE t(a, b)"), IsOk());
  BlockingSqliteConnection database(connection);
  EXPECT_THAT(connection.Transaction(
                  [&] {
                    for (bool synced : {false, true}) {
                      EXPECT_THAT(
                          RunOne(InsertOnce(database, synced)),
                          StatusIs(absl::StatusCode::kFailedPrecondition));
                    }
                    return absl::OkStatus();
                  },
                  Durability::kSync),
              IsOk());
  EXPECT_THAT(Rows(connection, "SELECT a FROM t"), IsOkAndHolds(IsEmpty()));
}

// A transaction that SQLite could not roll back is no other one: the next
// transaction rolls it back first.
TEST_F(SqliteTest, ATransactionFollowsOneThatCouldNotBeRolledBack) {
  ASSERT_OK_AND_ASSIGN(Connection connection,
                       ConnectionFactory{.path = Path("left")}.Open());
  ASSERT_THAT(connection.Exec("CREATE TABLE t(a, b)"), IsOk());
  BlockingSqliteConnection database(connection);
  int length = sqlite3_limit(connection.Get(), SQLITE_LIMIT_SQL_LENGTH, -1);
  EXPECT_THAT(connection.Transaction([&]() -> absl::Status {
    RETURN_IF_ERROR(InsertOne(connection));
    // So that it cannot read a ROLLBACK.
    sqlite3_limit(connection.Get(), SQLITE_LIMIT_SQL_LENGTH, 1);
    return bedrock::FailedPreconditionErrorBuilder() << "undo it";
  }),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  ASSERT_TRUE(connection.InTransaction());
  sqlite3_limit(connection.Get(), SQLITE_LIMIT_SQL_LENGTH, length);
  for (bool synced : {true, false}) {
    EXPECT_THAT(RunOne(InsertOnce(database, synced)), IsOk());
  }
  EXPECT_THAT(Rows(connection, "SELECT a FROM t"),
              IsOkAndHolds(ElementsAreArray({"1", "1"})));
}

// One that waits for its COMMIT is told of it, and one that waits for the
// connection never begins.
TEST_F(SqliteTest, ACancelledTransactionSaysWhetherItIsCommitted) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("cancelled")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  Request<absl::Status> first(*ring_, InsertOnce(*database, true));
  Request<absl::Status> second(*ring_, InsertOnce(*database, true));
  Request<absl::Status> third(*ring_, InsertOnce(*database, false));
  first.Start();
  second.Start();
  third.Start();
  ASSERT_THAT(first.result(), Eq(std::nullopt));
  first.Cancel();
  second.Cancel();
  third.Cancel();
  while (!first.result().has_value() || !second.result().has_value() ||
         !third.result().has_value()) {
    ASSERT_THAT(ring_->RunOnce(), IsOk());
  }
  EXPECT_THAT(first.result(), Optional(IsOk()));
  for (const auto &result : {second.result(), third.result()}) {
    EXPECT_THAT(result,
                Optional(ResultOf(bedrock::StatusToErrno, Eq(ECANCELED))));
  }
  EXPECT_THAT(RunOne(UseRaw(*database,
                            [](Connection &connection) {
                              EXPECT_THAT(
                                  Rows(connection, "SELECT a FROM t"),
                                  IsOkAndHolds(ElementsAreArray({"1"})));
                              return absl::OkStatus();
                            })),
              IsOk());
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

TEST_F(SqliteTest, ACancelledCloseClosesAfterTheUseBeforeIt) {
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("cancelled")})), IsOk());
  ASSERT_THAT(RunOne(MakeTable(*database)), IsOk());
  Request<absl::Status> use(*ring_, InsertOnce(*database, true));
  Request<absl::Status> close(*ring_, database->Close());
  use.Start();
  ASSERT_THAT(use.result(), Eq(std::nullopt));
  close.Cancel();
  close.Start();
  while (!use.result().has_value() || !close.result().has_value()) {
    ASSERT_THAT(ring_->RunOnce(), IsOk());
  }
  EXPECT_THAT(use.result(), Optional(IsOk()));
  EXPECT_THAT(close.result(), Optional(IsOk()));
  EXPECT_THAT(RunOne(UseRaw(*database,
                            [](Connection &connection) {
                              EXPECT_THAT(connection.Get(), IsNull());
                              return absl::OkStatus();
                            })),
              IsOk());
}

// The files of the database `path`, with the permissions and the size of each.
std::vector<std::string> FilesOf(const std::string &path) {
  std::vector<std::string> files;
  for (std::string_view end : {"", "-wal", "-shm", "-journal"}) {
    absl::StatusOr<struct stat> stat =
        bedrock::syscalls::stat(absl::StrCat(path, end));
    if (!stat.ok()) {
      files.push_back(absl::StrCat("database", end, " errno ",
                                   bedrock::StatusToErrno(stat.status())));
      continue;
    }
    files.push_back(absl::StrFormat(
        "database%s %03o %d", end, stat->st_mode & ACCESSPERMS, stat->st_size));
  }
  return files;
}

struct FilesCase {
  std::string_view name;
  std::string_view parameters = {};
  mode_t umask = 0;
  // Of a database that is there already, or 0.
  mode_t before = 0;
  int chunk = 0;
  std::string_view journal_mode = {};
  mode_t directory = ACCESSPERMS;
};

// SQLite's own code for it: the messages name the file.
std::string CodeOf(const absl::Status &status) {
  if (status.ok()) return "OK";
  absl::StatusOr<int> code = bedrock::sqlite3::GetSqliteCodeFromStatus(status);
  return code.ok() ? absl::StrCat(*code) : absl::StrCat(status);
}

// What there is of the database in and after a transaction.
absl::Status MakeFiles(Connection &database, const FilesCase &with,
                       const std::string &path,
                       std::vector<std::string> &seen) {
  int chunk = with.chunk;
  if (chunk != 0) {
    sqlite3_file_control(database.Get(), "main", SQLITE_FCNTL_CHUNK_SIZE,
                         &chunk);
  }
  auto look = [&] {
    std::vector<std::string> files = bedrock::BlockOnPurpose(
        "nothing else runs meanwhile", [&] { return FilesOf(path); });
    seen.insert(seen.end(), files.begin(), files.end());
  };
  for (std::string_view sql :
       {absl::StrCat("PRAGMA journal_mode=", with.journal_mode),
        std::string("CREATE TABLE IF NOT EXISTS t(a)"), std::string("BEGIN"),
        std::string("INSERT INTO t VALUES (zeroblob(9000))")}) {
    absl::StatusOr<std::vector<std::string>> rows = Rows(database, sql);
    seen.emplace_back(CodeOf(rows.status()));
  }
  look();
  absl::Status committed = database.ExecScript("COMMIT");
  seen.emplace_back(CodeOf(committed));
  look();
  return absl::OkStatus();
}

class SqliteMadeFilesTest : public SqliteTest,
                            public ::testing::WithParamInterface<FilesCase> {
 protected:
  // Root writes whatever the permissions say. The pool's threads begin with
  // what this one has.
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(capabilities_, bedrock::syscalls::capget());
    bedrock::syscalls::CapabilitySets fewer = capabilities_;
    fewer.effective.Remove(CAP_DAC_OVERRIDE);
    ASSERT_THAT(bedrock::syscalls::capset(fewer), IsOk());
    SqliteTest::SetUp();
  }
  void TearDown() override {
    SqliteTest::TearDown();
    ASSERT_THAT(bedrock::syscalls::capset(capabilities_), IsOk());
  }

  // The URI of a database `name`, which is there if it is to be.
  std::string UriOf(std::string_view name) const {
    if (GetParam().before != 0) {
      absl::StatusOr<Connection> made =
          ConnectionFactory{.path = Path(name)}.Open();
      EXPECT_THAT(made.status(), IsOk());
      EXPECT_THAT(Rows(*made, absl::StrCat("PRAGMA journal_mode=",
                                           GetParam().journal_mode))
                      .status(),
                  IsOk());
      EXPECT_THAT(made->Close(), IsOk());
      EXPECT_THAT(bedrock::syscalls::chmod(Path(name), GetParam().before),
                  IsOk());
    }
    return absl::StrCat("file:", Path(name), GetParam().parameters);
  }
  static constexpr int kFlags =
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI;

 private:
  bedrock::syscalls::CapabilitySets capabilities_;
};

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SqliteMadeFilesTest, AreAsSqlitesOwn) {
  std::string wanted_uri = UriOf("wanted");
  std::string got_uri = UriOf("got");
  ASSERT_THAT(bedrock::syscalls::chmod(directory_, GetParam().directory),
              IsOk());
  mode_t before = bedrock::syscalls::umask(GetParam().umask);
  std::vector<std::string> wanted;
  absl::StatusOr<Connection> theirs =
      ConnectionFactory{.path = wanted_uri, .flags = kFlags}.Open();
  absl::Status wanted_status = theirs.status();
  if (theirs.ok()) {
    wanted_status = MakeFiles(*theirs, GetParam(), Path("wanted"), wanted);
  }
  std::vector<std::string> got;
  std::unique_ptr<SqliteConnection> ours;
  absl::Status got_status =
      RunOne(OpenInto(ours, {.path = got_uri, .flags = kFlags}));
  if (ours != nullptr) {
    got_status = RunOne(UseRaw(*ours, [&](Connection &connection) {
      return MakeFiles(connection, GetParam(), Path("got"), got);
    }));
    EXPECT_THAT(RunOne(ours->Close()), IsOk());
  }
  bedrock::syscalls::umask(before);
  ASSERT_THAT(bedrock::syscalls::chmod(directory_, S_IRWXU), IsOk());
  EXPECT_THAT(CodeOf(got_status), Eq(CodeOf(wanted_status))) << got_status;
  EXPECT_THAT(got, ElementsAreArray(wanted));
}

// NOLINTNEXTLINE(modernize-type-traits): in the macro.
INSTANTIATE_TEST_SUITE_P(
    All, SqliteMadeFilesTest,
    ::testing::Values(
        FilesCase{.name = "ByTheUmask", .umask = 027, .journal_mode = "WAL"},
        FilesCase{.name = "JournalByTheUmask",
                  .umask = 077,
                  .journal_mode = "DELETE"},
        FilesCase{.name = "LogAsTheDatabase",
                  .umask = 077,
                  .before = 0664,
                  .journal_mode = "WAL"},
        FilesCase{.name = "JournalAsTheDatabase",
                  .umask = 022,
                  .before = 0660,
                  .journal_mode = "DELETE"},
        FilesCase{.name = "ReadOnly",
                  .parameters = "?mode=ro",
                  .umask = 022,
                  .before = 0644,
                  .journal_mode = "WAL"},
        FilesCase{.name = "ReadOnlyIndex",
                  .parameters = "?readonly_shm=1",
                  .umask = 022,
                  .before = 0644,
                  .journal_mode = "WAL"},
        FilesCase{
            .name = "NotToBeWritten", .before = 0444, .journal_mode = "DELETE"},
        FilesCase{
            .name = "LogNotToBeWritten", .before = 0444, .journal_mode = "WAL"},
        FilesCase{.name = "DirectoryNotToBeWritten",
                  .before = 0666,
                  .journal_mode = "DELETE",
                  .directory = 0555},
        FilesCase{.name = "NotThere",
                  .parameters = "?mode=ro&cache=shared",
                  .journal_mode = "WAL"},
        FilesCase{.name = "AsAnotherFile",
                  .parameters = "?modeof=/proc/self/exe&cache=private",
                  .journal_mode = "WAL"},
        FilesCase{.name = "BySectors",
                  .parameters = "?psow=0",
                  .journal_mode = "DELETE"},
        FilesCase{.name = "InChunks",
                  .umask = 022,
                  .chunk = 1 << 16,
                  .journal_mode = "DELETE"}),
    [](const auto &with) { return std::string(with.param.name); });

// What sqlite3_file_control says of `operation`, for a number.
template <typename Number>
std::string Control(Connection &database, int operation, Number number) {
  int code = sqlite3_file_control(database.Get(), "main", operation, &number);
  return absl::StrCat(operation, ": ", code, " ", number);
}

// The same for a text.
std::string TextOf(Connection &database, int operation) {
  void *text = nullptr;
  int code = sqlite3_file_control(database.Get(), "main", operation,
                                  static_cast<void *>(&text));
  EXPECT_THAT(code, Eq(SQLITE_OK));
  std::string copy(absl::NullSafeStringView(static_cast<const char *>(text)));
  sqlite3_free(text);
  return copy;
}

// What the file of the database `path` says to each of SQLite's questions
// (https://sqlite.org/c3ref/c_fcntl_begin_atomic_write.html).
absl::Status AskFile(Connection &database, const std::string &path,
                     std::string_view mode, std::vector<std::string> &answers) {
  constexpr int kNoOperation = 9999;
  constexpr sqlite3_int64 kRoom = 100'000;
  RETURN_IF_ERROR(database.ExecScript(absl::StrCat(
      "PRAGMA journal_mode=", mode, "; CREATE TABLE t(a); BEGIN IMMEDIATE")));
  for (int operation :
       {SQLITE_FCNTL_LOCKSTATE, SQLITE_FCNTL_LAST_ERRNO,
        SQLITE_FCNTL_PERSIST_WAL, SQLITE_FCNTL_POWERSAFE_OVERWRITE,
        SQLITE_FCNTL_HAS_MOVED, SQLITE_FCNTL_EXTERNAL_READER, kNoOperation}) {
    // To those that set something this is a question too.
    answers.push_back(Control(database, operation, -1));
  }
  answers.push_back(Control(database, SQLITE_FCNTL_POWERSAFE_OVERWRITE, 0));
  answers.push_back(Control(database, SQLITE_FCNTL_POWERSAFE_OVERWRITE, -1));
  answers.push_back(Control(database, SQLITE_FCNTL_SIZE_HINT, kRoom));
  std::string name = TextOf(database, SQLITE_FCNTL_TEMPFILENAME);
  answers.push_back(name.substr(0, name.rfind('_')));
  RETURN_IF_ERROR(database.ExecScript("COMMIT"));
  RETURN_IF_ERROR(bedrock::BlockOnPurpose("nothing else runs meanwhile", [&] {
    return bedrock::syscalls::rename(path, absl::StrCat(path, "-moved"));
  }));
  answers.push_back(Control(database, SQLITE_FCNTL_HAS_MOVED, -1));
  return absl::OkStatus();
}

TEST_F(SqliteTest, AFileAnswersAsSqlitesOwn) {
  for (std::string_view mode : {"WAL", "DELETE"}) {
    SCOPED_TRACE(mode);
    std::string path = Path(mode);
    std::vector<std::string> wanted;
    ASSERT_OK_AND_ASSIGN(Connection theirs,
                         ConnectionFactory{.path = path}.Open());
    ASSERT_THAT(AskFile(theirs, path, mode, wanted), IsOk());
    ASSERT_THAT(theirs.Close(), IsOk());
    std::vector<std::string> got;
    ASSERT_THAT(RunOne(OpenAndRun(path,
                                  [&](Connection &connection) {
                                    return AskFile(connection, path, mode, got);
                                  })),
                IsOk());
    EXPECT_THAT(got, ElementsAreArray(wanted));
  }
}

// Also one of this program, which SQLite's own does not tell.
TEST_F(SqliteTest, TellsOfAnotherReader) {
  ASSERT_OK_AND_ASSIGN(Connection reader,
                       ConnectionFactory{.path = Path("database")}.Open());
  ASSERT_THAT(reader.ExecScript("CREATE TABLE t(a); BEGIN; SELECT * FROM t"),
              IsOk());
  auto ask = [&](Connection &connection) -> absl::Status {
    RETURN_IF_ERROR(connection.ExecScript("SELECT * FROM t"));
    EXPECT_THAT(Control(connection, SQLITE_FCNTL_EXTERNAL_READER, -1),
                Eq("40: 0 1"));
    RETURN_IF_ERROR(bedrock::BlockOnPurpose("nothing else runs meanwhile", [&] {
      return reader.ExecScript("COMMIT");
    }));
    EXPECT_THAT(Control(connection, SQLITE_FCNTL_EXTERNAL_READER, -1),
                Eq("40: 0 0"));
    return absl::OkStatus();
  };
  EXPECT_THAT(RunOne(OpenAndRun(Path("database"), ask)), IsOk());
}

// Where temporary files go (https://sqlite.org/tempfiles.html).
class TemporaryPathTest : public SqliteTest,
                          public ::testing::WithParamInterface<std::string> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(TemporaryPathTest, IsAsSqlitesOwn) {
  // SQLite's own reads it when SQLite starts.
  ASSERT_THAT(sqlite3_shutdown(), Eq(SQLITE_OK));
  ASSERT_THAT(bedrock::syscalls::setenv("SQLITE_TMPDIR", GetParam(),
                                        /*overwrite=*/true),
              IsOk());
  auto directory = [](Connection &connection) {
    std::string path = TextOf(connection, SQLITE_FCNTL_TEMPFILENAME);
    return path.substr(0, path.rfind('/'));
  };
  ASSERT_OK_AND_ASSIGN(Connection theirs,
                       ConnectionFactory{.path = Path("theirs")}.Open());
  std::string wanted = directory(theirs);
  if (wanted == ".") {
    ASSERT_OK_AND_ASSIGN(std::string here, bedrock::syscalls::getcwd());
    wanted = absl::StrCat(here, "/.");
  }
  std::vector<std::string> got;
  EXPECT_THAT(RunOne(OpenAndRun(Path("ours"),
                                [&](Connection &connection) {
                                  got.push_back(directory(connection));
                                  return absl::OkStatus();
                                })),
              IsOk());
  ASSERT_THAT(theirs.Close(), IsOk());
  ASSERT_THAT(sqlite3_shutdown(), Eq(SQLITE_OK));
  ASSERT_THAT(bedrock::syscalls::unsetenv("SQLITE_TMPDIR"), IsOk());
  EXPECT_THAT(got, ElementsAreArray({wanted}));
}

// NOLINTNEXTLINE(modernize-type-traits): in the macro.
INSTANTIATE_TEST_SUITE_P(All, TemporaryPathTest,
                         ::testing::Values("/", ".", "/not-there",
                                           "/proc/self/exe", "/proc"));

// What SQLite does not ask of a VFS other than its default one, or at all.
TEST_F(SqliteTest, AProgramCanAskItsVfs) {
  std::string path = Path("temporary.file");
  auto ask = [&](Connection &connection) {
    sqlite3_vfs *vfs = nullptr;
    sqlite3_file_control(connection.Get(), "main", SQLITE_FCNTL_VFS_POINTER,
                         static_cast<void *>(&vfs));
    EXPECT_THAT(TextOf(connection, SQLITE_FCNTL_VFSNAME),
                Eq(std::string_view(vfs->zName)));
    constexpr size_t kLong = 16;
    std::string random(kLong, '\0');
    EXPECT_THAT(
        vfs->xRandomness(vfs, static_cast<int>(random.size()), random.data()),
        Eq(static_cast<int>(random.size())));
    EXPECT_THAT(random, ::testing::Ne(std::string(random.size(), '\0')));

    auto *file = static_cast<sqlite3_file *>(sqlite3_malloc(vfs->szOsFile));
    for (int flags : {SQLITE_OPEN_DELETEONCLOSE | SQLITE_OPEN_TEMP_DB,
                      // Of a database that its name does not tell.
                      SQLITE_OPEN_DELETEONCLOSE | SQLITE_OPEN_MAIN_JOURNAL}) {
      EXPECT_THAT(vfs->xOpen(vfs, path.c_str(), file,
                             flags | SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                             nullptr),
                  Eq(SQLITE_OK));
      EXPECT_THAT(file->pMethods->xClose(file), Eq(SQLITE_OK));
    }
    sqlite3_free(file);
    return absl::OkStatus();
  };
  EXPECT_THAT(RunOne(OpenAndRun(Path("database"), ask)), IsOk());
  EXPECT_THAT(bedrock::syscalls::stat(path).status(),
              ResultOf(bedrock::StatusToErrno, Eq(ENOENT)));
}

TEST_F(SqliteTest, HasAVfsOnTopOfSqlitesOwnAndNoOther) {
  sqlite3_vfs *unix = sqlite3_vfs_find("unix");
  ASSERT_THAT(sqlite3_vfs_unregister(unix), Eq(SQLITE_OK));
  std::unique_ptr<SqliteConnection> database;
  EXPECT_THAT(RunOne(OpenInto(database,
                              {.path = Path("database"), .vfs_name = "unix"})),
              ResultOf(bedrock::StatusToErrno, Eq(EINVAL)));
  EXPECT_THAT(RunOne(OpenInto(database, {.path = Path("database")})),
              StatusIs(absl::StatusCode::kInternal));
  ASSERT_THAT(sqlite3_vfs_register(unix, /*makeDflt=*/1), Eq(SQLITE_OK));
}

TEST_F(SqliteTest, OnlyReadsTheIndexIfAskedTo) {
  ASSERT_OK_AND_ASSIGN(Connection theirs,
                       ConnectionFactory{.path = Path("database")}.Open());
  ASSERT_THAT(theirs.ExecScript("CREATE TABLE t(a); INSERT INTO t VALUES(1)"),
              IsOk());
  std::unique_ptr<SqliteConnection> ours;
  ASSERT_THAT(RunOne(OpenInto(
                  ours, {.path = absl::StrCat("file:", Path("database"),
                                              "?readonly_shm=1"),
                         .flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI})),
              IsOk());
  EXPECT_THAT(RunOne(UseRaw(*ours,
                            [](Connection &connection) {
                              EXPECT_THAT(
                                  Rows(connection, "SELECT a FROM t"),
                                  IsOkAndHolds(ElementsAreArray({"1"})));
                              return absl::OkStatus();
                            })),
              IsOk());
  EXPECT_THAT(RunOne(ours->Close()), IsOk());
}

TEST_F(SqliteTest, ADirectoryIsNoDatabase) {
  EXPECT_THAT(CodeOf(ConnectionFactory{.path = directory_}.Open().status()),
              Eq(CodeOf(RunOne(OpenAndRun(directory_, [](Connection &) {
                return absl::OkStatus();
              })))));
}

// PRAGMA temp_store_directory calls the VFS while it has a mutex of all
// connections.
TEST_F(SqliteTest, SeveralMoveTheTemporaryFilesAtOnce) {
  // Often enough that one is in the middle of it when another begins.
  constexpr int kConnections = 4;
  constexpr int kTimes = 20;
  auto move = [&](Connection &connection) -> absl::Status {
    RETURN_IF_ERROR(connection.ExecScript("PRAGMA temp_store=FILE"));
    for (int i = 0; i < kTimes; ++i) {
      RETURN_IF_ERROR(connection.ExecScript(absl::StrCat(
          "CREATE TEMP TABLE t(a); PRAGMA temp_store_directory='", directory_,
          "'; CREATE TEMP TABLE t(a); PRAGMA temp_store_directory=''")));
    }
    return absl::OkStatus();
  };
  for (int i = 0; i < kConnections; ++i) {
    Add(OpenAndRun(Path(absl::StrCat("database", i)), move));
  }
  EXPECT_THAT(Finish(), Each(IsOk()));
  std::string moved;
  auto look = [&](Connection &connection) {
    absl::Status set = connection.ExecScript(
        absl::StrCat("PRAGMA temp_store_directory='", directory_, "'"));
    moved.append(TextOf(connection, SQLITE_FCNTL_TEMPFILENAME));
    set.Update(connection.ExecScript("PRAGMA temp_store_directory=''"));
    return set;
  };
  EXPECT_THAT(RunOne(OpenAndRun(Path("database"), look)), IsOk());
  EXPECT_THAT(moved, ::testing::StartsWith(directory_));
}

// The pool's threads stay where they began.
TEST_F(SqliteTest, ARelativePathIsOfTheCallersDirectory) {
  ASSERT_OK_AND_ASSIGN(std::string before, bedrock::syscalls::getcwd());
  // Has the pool begin.
  ASSERT_THAT(RunOne(OpenAndRun(Path("first"),
                                [](Connection &) { return absl::OkStatus(); })),
              IsOk());
  ASSERT_THAT(bedrock::syscalls::chdir(directory_), IsOk());
  absl::Status opened = RunOne(
      OpenAndRun("relative", [](Connection &) { return absl::OkStatus(); }));
  ASSERT_THAT(bedrock::syscalls::chdir(before), IsOk());
  EXPECT_THAT(opened, IsOk());
  EXPECT_THAT(bedrock::syscalls::stat(Path("relative")).status(), IsOk());
}

// Else what the program writes to stderr could go into the database.
TEST_F(SqliteTest, NoFileIsAStandardStream) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor input,
                       bedrock::AdoptInheritedDescriptor(STDIN_FILENO));
  ASSERT_THAT(input.Close(), IsOk());
  std::unique_ptr<SqliteConnection> database;
  ASSERT_THAT(RunOne(OpenInto(database, {.path = Path("database")})), IsOk());
  EXPECT_THAT(bedrock::syscalls::readlink("/proc/self/fd/0"),
              IsOkAndHolds("/dev/null"));
  EXPECT_THAT(RunOne(database->Close()), IsOk());
}

}  // namespace
}  // namespace co
