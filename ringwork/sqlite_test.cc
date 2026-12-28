// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A real database on a real ring, with its pages in memory and not. No proof:
// what this examines is SQLite itself, that it reads by the pread that it was
// given, gives up at its error and begins anew. Tried: a stand-in for SQLite,
// which would only assume that. What ReadInMemory and ReadIfInMemory make of
// it, for every answer of the kernel, is proved (ringwork/proof).
#include "ringwork/sqlite.h"

#include <fcntl.h>
#include <sqlite3.h>

#include <memory>
#include <optional>
#include <string>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/read_in_memory.h"
#include "ringwork/ring.h"
#include "ringwork/run_in_memory.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::bedrock::DirFd;
using ::bedrock::FileDescriptor;
using ::testing::AllOf;
using ::testing::Gt;
using ::testing::Le;

namespace sys = ::bedrock::syscalls;

struct Close {
  void operator()(sqlite3 *absl_nullable database) const {
    EXPECT_EQ(sqlite3_close(database), SQLITE_OK);
  }
  void operator()(sqlite3_stmt *absl_nullable statement) const {
    // It answers the statement's last error again.
    sqlite3_finalize(statement);
  }
};
struct Free {
  void operator()(sqlite3_file *absl_nullable file) const {
    sqlite3_free(file);
  }
};
using Database = std::unique_ptr<sqlite3, Close>;

absl::Status Checked(sqlite3 *absl_nonnull database, int result) {
  if (result == SQLITE_OK) return absl::OkStatus();
  return bedrock::InternalErrorBuilder() << sqlite3_errmsg(database);
}

absl::StatusOr<Database> Open(const std::string &path) {
  sqlite3 *absl_nullable database = nullptr;
  int result = sqlite3_open(path.c_str(), &database);
  Database opened(database);
  if (result != SQLITE_OK) {
    return bedrock::InternalErrorBuilder() << "sqlite3_open";
  }
  return opened;
}

// Enough rows for a tree of three levels: 100,000 of about 40 bytes.
constexpr char kFill[] =
    "PRAGMA journal_mode = WAL;"
    "CREATE TABLE links (id INTEGER PRIMARY KEY, target TEXT);"
    "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n"
    "                        WHERE i < 100000)"
    "INSERT INTO links SELECT i, 'the target of a symbolic link ' || i FROM n;"
    "PRAGMA wal_checkpoint(TRUNCATE);";

class SqliteTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_THAT(PrepareSqlite(), IsOk());
    ASSERT_OK_AND_ASSIGN(std::string dir,
                         sys::mkdtemp(::testing::TempDir() + "/sqlite.XXXXXX"));
    path_ = dir + "/database";
    ASSERT_OK_AND_ASSIGN(database_, Open(path_));
    ASSERT_THAT(
        Checked(database_.get(), sqlite3_exec(database_.get(), kFill, nullptr,
                                              nullptr, nullptr)),
        IsOk());
    ASSERT_OK_AND_ASSIGN(wake_, sys::eventfd(0));
    ASSERT_OK_AND_ASSIGN(ring_, Ring::Create(8, calls_, wake_, [] {}));
  }

  // Leaves no page of the database in memory, SQLite's own included.
  void Forget() {
    ASSERT_EQ(sqlite3_db_release_memory(database_.get()), SQLITE_OK);
    ASSERT_OK_AND_ASSIGN(FileDescriptor file,
                         sys::openat(DirFd::kCwd, path_, O_RDONLY));
    ASSERT_THAT(sys::fsync(file), IsOk());
    ASSERT_THAT(sys::posix_fadvise(file, 0, 0, POSIX_FADV_DONTNEED), IsOk());
  }

  // The first column of the first row of `query`.
  absl::Status First(const std::string &query, std::string &value) {
    ++runs_;
    sqlite3_stmt *absl_nullable made = nullptr;
    int result =
        sqlite3_prepare_v2(database_.get(), query.c_str(), -1, &made, nullptr);
    std::unique_ptr<sqlite3_stmt, Close> statement(made);
    if (result != SQLITE_OK) return Checked(database_.get(), result);
    result = sqlite3_step(made);
    if (result != SQLITE_ROW) return Checked(database_.get(), result);
    value = absl::StrCat(
        reinterpret_cast<const char *>(sqlite3_column_text(made, 0)));
    return absl::OkStatus();
  }

  // `query`'s answer on the ring.
  absl::StatusOr<std::string> Read(const std::string &query) {
    runs_ = 0;
    blocked_ = 0;
    std::string value;
    auto call = [&] { return First(query, value); };
    auto blocking = [&] {
      ++blocked_;
      return bedrock::BlockOnPurpose("this thread is the test's pool",
                                     [&] { return First(query, value); });
    };
    Request<absl::Status> request(*ring_, ReadInMemory(call, blocking));
    request.Start();
    std::optional<absl::Status> &result = request.result();
    while (!result.has_value()) RETURN_IF_ERROR(ring_->RunOnce());
    RETURN_IF_ERROR(*result);
    return value;
  }

  std::string path_;
  absl_nullable Database database_;
  FileDescriptor wake_;
  // Gets what the ring cannot do: here ReadInMemory's `blocking`.
  FakeIo calls_;
  absl_nullable std::unique_ptr<Ring> ring_;
  int runs_ = 0;
  int blocked_ = 0;
};

TEST_F(SqliteTest, APageThatIsNotInMemoryIsBroughtAndTheCallMadeAgain) {
  calls_.FinishAtOnce();
  for (int id : {1, 50000, 100000}) {
    Forget();
    std::string query =
        absl::StrCat("SELECT target FROM links WHERE id = ", id);
    std::string target = absl::StrCat("the target of a symbolic link ", id);
    ASSERT_OK_AND_ASSIGN(std::string cold, Read(query));
    EXPECT_EQ(cold, target);
    // At most the schema's page and one for each level, and the last run.
    EXPECT_THAT(runs_, AllOf(Gt(1), Le(5)));

    ASSERT_OK_AND_ASSIGN(std::string warm, Read(query));
    EXPECT_EQ(warm, target);
    EXPECT_EQ(runs_, 1);
    EXPECT_EQ(blocked_, 0);
  }
}

TEST_F(SqliteTest, AScanOfManyPagesEndsWhereItMayBlock) {
  calls_.FinishAtOnce();
  Forget();
  ASSERT_OK_AND_ASSIGN(std::string rows,
                       Read("SELECT sum(length(target) > 0) FROM links"));
  EXPECT_EQ(rows, "100000");
  EXPECT_THAT(runs_, AllOf(Gt(1), Le(kMostCalls + 1)));
}

TEST(PrepareSqliteTest, AReadWaitsWhereTheFileSystemCannotTellWhatIsInMemory) {
  ASSERT_THAT(PrepareSqlite(), IsOk());
  sqlite3_vfs *const vfs = sqlite3_vfs_find("unix");
  ASSERT_NE(vfs, nullptr);
  std::unique_ptr<sqlite3_file, Free> file(
      static_cast<sqlite3_file *>(sqlite3_malloc(vfs->szOsFile)));
  // procfs has no RWF_NOWAIT.
  ASSERT_EQ(vfs->xOpen(vfs, "/proc/self/status", file.get(),
                       SQLITE_OPEN_READONLY | SQLITE_OPEN_MAIN_DB, nullptr),
            SQLITE_OK);
  std::string start = "?????";
  {
    RunInMemory run;
    EXPECT_EQ(file->pMethods->xRead(file.get(), start.data(),
                                    static_cast<int>(start.size()), 0),
              SQLITE_OK);
    EXPECT_FALSE(run.missed());
  }
  EXPECT_EQ(start, "Name:");
  EXPECT_EQ(file->pMethods->xClose(file.get()), SQLITE_OK);
}

TEST(PrepareSqliteTest, SaysThatThereIsNoPreadToSet) {
  sqlite3_vfs *const unix_vfs = sqlite3_vfs_find("unix");
  ASSERT_NE(unix_vfs, nullptr);
  ASSERT_EQ(sqlite3_vfs_unregister(unix_vfs), SQLITE_OK);
  EXPECT_THAT(PrepareSqlite(), StatusIs(absl::StatusCode::kInternal));

  // One of before SQLite 3.7.6, which has no xSetSystemCall.
  sqlite3_vfs old = *unix_vfs;
  old.iVersion = 2;
  ASSERT_EQ(sqlite3_vfs_register(&old, 0), SQLITE_OK);
  EXPECT_THAT(PrepareSqlite(), StatusIs(absl::StatusCode::kInternal));
  ASSERT_EQ(sqlite3_vfs_unregister(&old), SQLITE_OK);

  // One that reads by another call (HAVE_PREAD64).
  sqlite3_vfs other = *unix_vfs;
  other.xGetSystemCall = [](sqlite3_vfs *absl_nonnull,
                            const auto *absl_nullable) {
    return sqlite3_syscall_ptr{};
  };
  ASSERT_EQ(sqlite3_vfs_register(&other, 0), SQLITE_OK);
  EXPECT_THAT(PrepareSqlite(), StatusIs(absl::StatusCode::kInternal));
  ASSERT_EQ(sqlite3_vfs_unregister(&other), SQLITE_OK);
  ASSERT_EQ(sqlite3_vfs_register(unix_vfs, 1), SQLITE_OK);
}

}  // namespace
}  // namespace co
