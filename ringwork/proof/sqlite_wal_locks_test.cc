// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// SqliteWalLocks beside another connection, from every state of the two: what a
// crash of the machine has left of the index is never used, and never emptied
// under somebody. The other one may begin and end to use the file between any
// two calls of Join, by the same rules. So this holds for any number of them.
//
// Not covered: the system calls (the stand-in is proof_only/
// sqlite_wal_byte_locks_stub.cc; gtest runs this with the kernel, where the
// other one stays as it is); and which locks SQLite asks for, which is its own
// algorithm (https://sqlite.org/walformat.html).
#include "ringwork/sqlite_wal_locks.h"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "gtest/gtest.h"
#include "ringwork/proof/sqlite_wal_lock_steps.h"
#include "ringwork/sqlite_byte_locks.h"

namespace co {

// A friend of SqliteWalLocks.
class SqliteWalLocksProof {
 public:
  static void SetHeld(SqliteWalLocks &locks, unsigned held) {
    locks.held_ = held;
  }
  static unsigned Held(const SqliteWalLocks &locks) { return locks.held_; }
};

namespace {

using ::bedrock::Any32UpTo;
using ::bedrock::Either;

constexpr uint32_t kAll = (1U << 8U) - 1;
constexpr unsigned kReaders = 0xf8;  // WAL_READ_LOCK(0) to (4) there

unsigned AllOf(const WalLocks &locks) { return locks.read | locks.write; }

WalLocks AnyLocks(const void *absl_nonnull read,
                  const void *absl_nonnull write) {
  unsigned written = Any32UpTo(write, kAll);
  return {.read = Any32UpTo(read, kAll) & ~written, .write = written};
}

bool MayBeTogether(const WalLocks &one, const WalLocks &other) {
  return (one.write & AllOf(other)) == 0 && (other.write & AllOf(one)) == 0;
}

// Two open files of one index.
class Files {
 public:
  Files(const WalLocks &own, const WalLocks &other) {
#ifndef BEDROCK_PROOF
    std::string path = ::testing::TempDir() + "/sqlite_wal.XXXXXX";
    absl::StatusOr<bedrock::FileDescriptor> first =
        bedrock::syscalls::mkstemp(path);
    EXPECT_TRUE(first.ok()) << first.status();
    absl::StatusOr<bedrock::FileDescriptor> second =
        bedrock::syscalls::open(path, O_RDWR);
    EXPECT_TRUE(second.ok()) << second.status();
    bedrock::LogIfFailed(bedrock::syscalls::unlink(path),
                         "a file of this test stays behind");
    files_[0] = *std::move(first);
    files_[1] = *std::move(second);
    Place(0, own);
    Place(1, other);
#endif
    g_sqlite_wal_kernel = {.files = {files_.data(), &files_[1]},
                           .locks = {own, other},
                           .stale = false,
                           .other_moves = false,
                           .may_fail = false,
                           .failed = false};
  }
  const bedrock::FileDescriptor &operator[](size_t index) const {
    return files_.at(index);
  }

 private:
#ifndef BEDROCK_PROOF
  void Place(size_t index, const WalLocks &locks) const {
    // WALINDEX_LOCK_OFFSET in wal.c of SQLite 3.53.4.
    constexpr off_t kFirst = 120;
    for (int i = 0; i < kWalLocks; ++i) {
      unsigned bit = 1U << static_cast<unsigned>(i);
      if ((AllOf(locks) & bit) == 0) continue;
      LockType type = (locks.write & bit) != 0 ? F_WRLCK : F_RDLCK;
      EXPECT_TRUE(LockBytes(files_.at(index), type, kFirst + i, 1).ok());
    }
  }
#endif

  std::array<bedrock::FileDescriptor, 2> files_;
};

// What Join has done to an index that nobody uses.
class Emptying {
 public:
  explicit Emptying(bool fails) : fails_(fails) {}

  absl::Status operator()() {
    SqliteWalKernel &kernel = g_sqlite_wal_kernel;
#ifdef BEDROCK_PROOF
    bedrock::Check((AllOf(kernel.locks[1]) & kInUse) == 0,
                   "nobody else uses what is emptied");
    bedrock::Check((kernel.locks[0].write & kInUse) != 0,
                   "nobody else can begin to use what is emptied");
#endif
    if (fails_) return bedrock::ErrnoToStatus(EIO, "");
    done_ = true;
    kernel.stale = false;
    return absl::OkStatus();
  }
  bool done() const { return done_; }

 private:
  bool fails_;
  bool done_ = false;
};

PROVED_TEST(SqliteWalLocksTest, JoinLetsNobodyReadWhatACrashLeft) {
  SqliteWalKernel &kernel = g_sqlite_wal_kernel;
  constexpr uint32_t kMostType = 2;
  constexpr std::array<LockType, kMostType + 1> kTypes = {F_UNLCK, F_RDLCK,
                                                          F_WRLCK};
  LockType other = kTypes.at(Any32UpTo("other", kMostType));
  bool stale = Either("stale");
  // Whoever shares it has seen to that.
  if (stale && other == F_RDLCK) return;
  Files files({}, {.read = other == F_RDLCK ? kInUse : 0,
                   .write = other == F_WRLCK ? kInUse : 0});
  SqliteWalLocks locks(files[0]);
  kernel.stale = stale;
  kernel.other_moves = Either("the other one goes on");
  kernel.may_fail = Either("calls may fail");
  bool only_read = Either("only read");
  bool emptying_fails = Either("emptying fails");
  Emptying empty(emptying_fails);

  SqliteWalLocks::Joined joined = locks.Join(only_read, empty);

  EXPECT_TRUE(joined.code != SQLITE_OK || !kernel.stale);
  EXPECT_TRUE(locks.joined() == (joined.code == SQLITE_OK));
  EXPECT_TRUE(!only_read || !empty.done());
  EXPECT_TRUE(joined.code != SQLITE_OK || joined.status.ok());
  if (!kernel.other_moves) {
    EXPECT_TRUE(kernel.failed || other != F_WRLCK ||
                joined.code == SQLITE_BUSY);
    EXPECT_TRUE(kernel.failed || other != F_RDLCK || joined.code == SQLITE_OK);
    bool first = other == F_UNLCK && !emptying_fails;
    int wanted = only_read ? SQLITE_READONLY_CANTINIT : SQLITE_OK;
    EXPECT_TRUE(kernel.failed || !first || joined.code == wanted);
  }
#ifdef BEDROCK_PROOF
  const WalLocks &own = kernel.locks[0];
  EXPECT_TRUE(joined.code != SQLITE_OK ||
              own == (WalLocks{.read = kInUse, .write = 0}));
  // The caller keeps the file open then.
  EXPECT_TRUE(joined.code != SQLITE_READONLY_CANTINIT || AllOf(own) == 0);
#endif
  SOMETIMES(joined.code == SQLITE_OK && empty.done());
  SOMETIMES(joined.code == SQLITE_OK && !empty.done());
#ifdef BEDROCK_PROOF
  SOMETIMES(joined.code == SQLITE_BUSY && other == F_UNLCK);
#endif
}

#ifdef BEDROCK_PROOF
// Whether `own` has what a Lock was asked for, or has given it up.
bool Has(const WalLocks &own, int first, int count, bool unlock, bool shared) {
  unsigned bits = ((1U << static_cast<unsigned>(count)) - 1)
                  << static_cast<unsigned>(first);
  if (unlock) return (AllOf(own) & bits) == 0;
  return ((shared ? own.read : own.write) & bits) == bits;
}
#endif

PROVED_TEST(SqliteWalLocksTest, LockTakesWhatIsAskedOrNothing) {
  WalLocks before = AnyLocks("own read", "own write");
  WalLocks other = AnyLocks("other read", "other write");
  int first = static_cast<int>(Any32UpTo("first", SQLITE_SHM_NLOCK - 1));
  int count = 1 + static_cast<int>(Any32UpTo("count", SQLITE_SHM_NLOCK - 1));
  bool unlock = Either("unlock");
  bool shared = Either("shared");
  if (!MayBeTogether(before, other)) return;
  if (first + count > SQLITE_SHM_NLOCK) return;
  Files files(before, other);
  SqliteWalLocks locks(files[0]);
  SqliteWalLocksProof::SetHeld(locks, AllOf(before));
  g_sqlite_wal_kernel.may_fail = Either("calls may fail");

  int code =
      locks.Lock(first, count,
                 (unlock ? SQLITE_SHM_UNLOCK : SQLITE_SHM_LOCK) |
                     (shared ? SQLITE_SHM_SHARED : SQLITE_SHM_EXCLUSIVE));

  unsigned bits = ((1U << static_cast<unsigned>(count)) - 1)
                  << static_cast<unsigned>(first);
  bool in_the_way =
      !unlock && (bits & (shared ? other.write : AllOf(other))) != 0;
  int wanted = in_the_way ? SQLITE_BUSY : SQLITE_OK;
  if (g_sqlite_wal_kernel.failed) wanted = SQLITE_IOERR_SHMLOCK;
  EXPECT_TRUE(code == wanted);
#ifdef BEDROCK_PROOF
  const WalLocks &own = g_sqlite_wal_kernel.locks[0];
  bool taken = code == SQLITE_OK;
  EXPECT_TRUE(!taken || Has(own, first, count, unlock, shared));
  unsigned others = taken ? ~bits : ~0U;
  EXPECT_TRUE((own.read & others) == (before.read & others));
  EXPECT_TRUE((own.write & others) == (before.write & others));
  EXPECT_TRUE(SqliteWalLocksProof::Held(locks) == AllOf(own));
  EXPECT_TRUE(g_sqlite_wal_kernel.locks[1] == other);
#endif
  SOMETIMES(code == SQLITE_OK && !unlock && !shared);
  SOMETIMES(code == SQLITE_BUSY && shared);
}

PROVED_TEST(SqliteWalLocksTest, AnyReaderSeesTheOthersAlone) {
  WalLocks own = AnyLocks("own read", "own write");
  WalLocks other = AnyLocks("other read", "other write");
  if (!MayBeTogether(own, other)) return;
  Files files(own, other);
  SqliteWalLocks locks(files[0]);
  g_sqlite_wal_kernel.may_fail = Either("calls may fail");

  absl::StatusOr<bool> any = locks.AnyReader();

  EXPECT_TRUE(any.ok() == !g_sqlite_wal_kernel.failed);
  if (any.ok()) {
    EXPECT_TRUE(*any == ((AllOf(other) & kReaders) != 0));
  }
  SOMETIMES(any.ok() && *any);
  SOMETIMES(any.ok() && !*any && AllOf(other) != 0);
}

}  // namespace
}  // namespace co
