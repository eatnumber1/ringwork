// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// SQLite in coroutines when a system call fails, each one in turn: what it said
// is committed is there, and nothing is there in part.
//
// No proof: crux runs the real SQLite (dircachefs, tools/sqlite_proof), but not
// tried is that together with the switch of stacks, for which the proofs of
// co::Stack have a stand-in. What a sync promises after
// one that failed is proved (ringwork/proof/durable_sync_test.cc).
#include <sqlite3.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/blocking.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/sqlite.h"
#include "ringwork/sqlite_commit.h"
#include "ringwork/status_macros.h"
#include "ringwork/testonly/failing_calls.h"
#include "ringwork/testonly/sqlite_raw.h"
#include "ringwork/testonly/sqlite_rows.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::bedrock::sqlite3::Connection;
using ::bedrock::sqlite3::ConnectionFactory;
using ::testing::AnyOf;
using ::testing::Combine;
using ::testing::Eq;
using ::testing::Values;

// Carries each operation out at once. Of one that a ring would have, `calls`
// counts the operation and not its system calls.
class CallingIo final : public Io {
 public:
  explicit CallingIo(FailingCalls &calls) : calls_(calls) {}

  std::optional<int> Submit(Operation &operation) override {
    return bedrock::BlockOnPurpose("this Io makes each call at once", [&] {
      if (!operation.Entry().has_value()) return operation.Call();
      if (calls_.Fails()) return -calls_.error();
      return calls_.Paused([&] { return operation.Call(); });
    });
  }
  // Nothing is in flight.
  void Cancel(Operation & /*operation*/) override { __builtin_trap(); }
  Inbox &inbox() override { return inbox_; }

 private:
  FailingCalls &calls_;
  Inbox inbox_{[] {}};
};

absl::StatusOr<std::string> First(Connection &database, std::string_view sql) {
  ASSIGN_OR_RETURN(std::vector<std::string> rows, Rows(database, sql));
  return rows.empty() ? "nothing" : rows.front();
}

constexpr int kCommits = 4;

absl::Status Commit(Connection &database, int number) {
  return database.Transaction(
      [&]() -> absl::Status {
        for (int half : {0, 1}) {
          // Long enough for pages of its own.
          RETURN_IF_ERROR(
              database.Exec(absl::StrCat("INSERT INTO t VALUES(", number, ", ",
                                         half, ", hex(zeroblob(3000)))")));
        }
        return absl::OkStatus();
      },
      bedrock::sqlite3::Durability::kSync);
}

// Goes on after a failure, and notes which commits it was told are done.
Co<absl::Status> CommitSeveral(std::string path, std::string_view mode,
                               std::vector<bool> &done) {
  CO_ASSIGN_OR_RETURN(std::unique_ptr<SqliteConnection> database,
                      co_await SqliteConnection::Open({.path = path}));
  // Open has made it "WAL".
  CO_RETURN_IF_ERROR(co_await UseRaw(*database, [&](Connection &connection) {
    // The database gets its room in steps of this.
    int chunk = 1 << 14;
    sqlite3_file_control(connection.Get(), "main", SQLITE_FCNTL_CHUNK_SIZE,
                         &chunk);
    return First(connection, absl::StrCat("PRAGMA journal_mode=", mode))
        .status();
  }));
  absl::Status filled = co_await UseRaw(*database, [](Connection &connection) {
    // A cache of one page, so that the table is in a file.
    return connection.ExecScript(
        "PRAGMA temp_store=FILE; CREATE TEMP TABLE big(filler);"
        "PRAGMA temp.cache_size=1; INSERT INTO big VALUES(zeroblob(9000));"
        "INSERT INTO big SELECT * FROM big; CREATE INDEX i ON big(filler)");
  });
  bedrock::BlockOnPurpose("a test may log", [&] {
    bedrock::LogIfFailed(filled, "a temporary table");
  });
  CO_RETURN_IF_ERROR(co_await UseRaw(*database, [](Connection &connection) {
    for (int question :
         {SQLITE_FCNTL_HAS_MOVED, SQLITE_FCNTL_EXTERNAL_READER}) {
      int answer = 0;
      sqlite3_file_control(connection.Get(), "main", question, &answer);
    }
    return absl::OkStatus();
  }));
  for (int i = 0; i < kCommits; ++i) {
    absl::Status committed = co_await UseRaw(
        *database,
        [&](Connection &connection) { return Commit(connection, i); });
    done[static_cast<size_t>(i)] = committed.ok();
  }
  // It writes nothing, so it has to sync the log itself.
  auto nothing = [](Connection &) { return absl::OkStatus(); };
  absl::StatusOr<Synced> synced = co_await database->SyncedTransaction(nothing);
  CO_RETURN_IF_ERROR(co_await UseRaw(*database, [&](Connection &connection) {
    if (synced.ok()) {
      EXPECT_THAT(mode, Eq("WAL"));
      EXPECT_THAT(connection.StorageFailure(), IsOk());
    }
    return absl::OkStatus();
  }));
  co_return co_await database->Close();
}

class SqliteFailuresTest
    : public ::testing::TestWithParam<std::tuple<std::string_view, int>> {
 protected:
  // Fails the call `at`, and looks at what is there then. False if there
  // are not as many.
  bool Fail(size_t at) {
    std::string path = absl::StrCat(directory_, "/", at);
    auto [mode, error] = GetParam();
    MakeDatabase(path);
    std::vector<bool> done(kCommits);
    bool has_failed_one = false;
    {
      FailingCalls calls(at, error);
      CallingIo io(calls);
      Request<absl::Status> request(io, CommitSeveral(path, mode, done));
      request.Start();
      while (!request.result().has_value()) io.turns().RunPutOff();
      has_failed_one = calls.has_failed_one();
    }
    Look(path, done);
    return has_failed_one;
  }

  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(directory_, bedrock::syscalls::mkdtemp(absl::StrCat(
                                         ::testing::TempDir(), "/sf.XXXXXX")));
  }

 private:
  static void MakeDatabase(const std::string &path) {
    ASSERT_OK_AND_ASSIGN(Connection database,
                         ConnectionFactory{.path = path}.Open());
    ASSERT_THAT(database.Exec("CREATE TABLE t(number, half, filler)"), IsOk());
    // More than the umask lets a new file have.
    ASSERT_THAT(bedrock::syscalls::chmod(path, DEFFILEMODE), IsOk());
  }
  static void Look(const std::string &path, const std::vector<bool> &done) {
    ASSERT_OK_AND_ASSIGN(Connection database,
                         ConnectionFactory{.path = path}.Open());
    EXPECT_THAT(First(database, "PRAGMA integrity_check"),
                IsOkAndHolds(Eq("ok")));
    for (int i = 0; i < kCommits; ++i) {
      absl::StatusOr<std::string> rows = First(
          database, absl::StrCat("SELECT count(*) FROM t WHERE number=", i));
      if (done.at(static_cast<size_t>(i))) {
        EXPECT_THAT(rows, IsOkAndHolds(Eq("2"))) << "commit " << i;
      } else {
        EXPECT_THAT(rows, IsOkAndHolds(AnyOf(Eq("0"), Eq("2"))))
            << "commit " << i;
      }
    }
  }

  std::string directory_;
};

std::string NameOf(
    const ::testing::TestParamInfo<SqliteFailuresTest::ParamType> &test) {
  return absl::StrCat(std::get<0>(test.param), "Errno",
                      std::get<1>(test.param));
}

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SqliteFailuresTest, WhatItSaidIsCommittedIsThereAndNothingInPart) {
  size_t at = 0;
  while (Fail(at)) {
    ASSERT_FALSE(HasFailure()) << "the call " << at << " failed";
    ++at;
  }
  // Each commit has some writes and a sync.
  EXPECT_THAT(at, ::testing::Gt(size_t{kCommits} * 3));
}

// NOLINTNEXTLINE(modernize-type-traits): in the macro.
INSTANTIATE_TEST_SUITE_P(All, SqliteFailuresTest,
                         Combine(Values("DELETE", "WAL"),
                                 Values(EIO, ENOSPC, EPERM, EACCES)),
                         NameOf);
// The others that SQLite tells apart, each only for some calls.
// NOLINTNEXTLINE(modernize-type-traits): in the macro.
INSTANTIATE_TEST_SUITE_P(Some, SqliteFailuresTest,
                         Combine(Values("WAL"),
                                 Values(EAGAIN, ETIMEDOUT, EBUSY, EINTR, ENOLCK,
                                        ENXIO, ERANGE)),
                         NameOf);

}  // namespace
}  // namespace co
