// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// SqliteLock from every state of two connections, also those that a failed call
// has left with more locks than their level's: each step does what SQLite asks
// of a VFS (https://sqlite.org/lockingv3.html), and leaves no two of them
// with locks that are not to be together. So any number of steps does, in any
// order, as each step is one system call after the other and the kernel lets
// two locks that are in each other's way never be held at once.
//
// Not covered: the system calls (the stand-in is proof_only/
// sqlite_byte_locks_stub.cc; gtest runs this with the kernel).
#include "ringwork/sqlite_lock.h"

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
#include "ringwork/proof/sqlite_lock_steps.h"
#include "ringwork/sqlite_byte_locks.h"

namespace co {

// A friend of SqliteLock.
class SqliteLockProof {
 public:
  static void SetLevel(SqliteLock &lock, int level) { lock.level_ = level; }
};

namespace {

using ::bedrock::Any32UpTo;
using ::bedrock::Either;

// PENDING_BYTE and SHARED_SIZE in os.h of SQLite 3.53.4.
constexpr off_t kPending = 0x40000000;
constexpr off_t kSharedCount = 510;

// One connection as earlier steps have left it.
struct State {
  int level;
  // EXCLUSIVE straight from SHARED, to roll back a journal.
  bool direct;
};
State AnyState(const void *absl_nonnull level,
               const void *absl_nonnull direct) {
  return {.level = static_cast<int>(Any32UpTo(level, SQLITE_LOCK_EXCLUSIVE)),
          .direct = Either(direct)};
}

SqliteLocks LocksOf(State state) {
  bool writes = state.level >= SQLITE_LOCK_RESERVED &&
                (state.level != SQLITE_LOCK_EXCLUSIVE || !state.direct);
  bool pending = writes && state.level >= SQLITE_LOCK_PENDING;
  LockType shared = F_WRLCK;
  if (state.level < SQLITE_LOCK_EXCLUSIVE) shared = F_RDLCK;
  if (state.level == SQLITE_LOCK_NONE) shared = F_UNLCK;
  return {.pending = static_cast<LockType>(pending ? F_WRLCK : F_UNLCK),
          .reserved = static_cast<LockType>(writes ? F_WRLCK : F_UNLCK),
          .shared = shared};
}

bool Conflict(LockType one, LockType other) {
  return one != F_UNLCK && other != F_UNLCK &&
         (one == F_WRLCK || other == F_WRLCK);
}
bool Conflict(const SqliteLocks &one, const SqliteLocks &other) {
  return Conflict(one.pending, other.pending) ||
         Conflict(one.reserved, other.reserved) ||
         Conflict(one.shared, other.shared);
}

// `wanted`, or a stronger one that two of the bits of `more` say.
LockType WithMore(LockType wanted, uint32_t more) {
  if (wanted == F_WRLCK || (more & 2U) != 0) return F_WRLCK;
  if (wanted == F_RDLCK || (more & 1U) != 0) return F_RDLCK;
  return F_UNLCK;
}
constexpr uint32_t kBitsOfOne = 2;
constexpr uint32_t kMostMore = (1U << (3 * kBitsOfOne)) - 1;
// What a connection has that a failed call may have left with more than
// LocksOf(state).
SqliteLocks AnyLocksOf(State state, const void *absl_nonnull more) {
  uint32_t bits = Any32UpTo(more, kMostMore);
  SqliteLocks wanted = LocksOf(state);
  return {.pending = WithMore(wanted.pending, bits),
          .reserved = WithMore(wanted.reserved, bits >> kBitsOfOne),
          .shared = WithMore(wanted.shared, bits >> (2 * kBitsOfOne))};
}

// Whether the two may be at once: one writer, and none beside a reader once it
// writes to the database.
bool MayBeTogether(State one, State other) {
  if (one.level == SQLITE_LOCK_NONE || other.level == SQLITE_LOCK_NONE) {
    return true;
  }
  if (one.level == SQLITE_LOCK_EXCLUSIVE ||
      other.level == SQLITE_LOCK_EXCLUSIVE) {
    return false;
  }
  return one.level < SQLITE_LOCK_RESERVED || other.level < SQLITE_LOCK_RESERVED;
}

// Two open files of one database.
class Files {
 public:
  Files() {
#ifndef BEDROCK_PROOF
    std::string path = ::testing::TempDir() + "/sqlite_lock.XXXXXX";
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
#endif
    constexpr SqliteLocks kNone = {
        .pending = F_UNLCK, .reserved = F_UNLCK, .shared = F_UNLCK};
    g_sqlite_lock_kernel = {.files = {files_.data(), &files_[1]},
                            .locks = {kNone, kNone},
                            .may_fail = false,
                            .failed = false};
  }
  const bedrock::FileDescriptor &operator[](size_t index) const {
    return files_.at(index);
  }

  void Lock(size_t index, const SqliteLocks &locks) const {
    Place(index, locks.pending, kPending, 1);
    Place(index, locks.reserved, kPending + 1, 1);
    Place(index, locks.shared, kPending + 2, kSharedCount);
  }

 private:
  void Place(size_t index, LockType type, off_t first, off_t count) const {
    if (type == F_UNLCK) return;
    absl::Status placed = LockBytes(files_.at(index), type, first, count);
    EXPECT_TRUE(placed.ok());
  }

  std::array<bedrock::FileDescriptor, 2> files_;
};

#ifdef BEDROCK_PROOF
bool AtLeast(LockType held, LockType wanted) {
  return wanted == F_UNLCK || held == F_WRLCK || held == wanted;
}
bool AtLeast(const SqliteLocks &held, const SqliteLocks &wanted) {
  return AtLeast(held.pending, wanted.pending) &&
         AtLeast(held.reserved, wanted.reserved) &&
         AtLeast(held.shared, wanted.shared);
}

#endif

// That the open file `index` has at least the locks `wanted`, or exactly those.
// The proof alone can see it.
void ExpectLocks(size_t index, const SqliteLocks &wanted, bool exactly) {
#ifdef BEDROCK_PROOF
  const SqliteLocks &held = g_sqlite_lock_kernel.locks.at(index);
  EXPECT_TRUE(AtLeast(held, wanted));
  EXPECT_TRUE(!exactly || held == wanted);
#else
  static_cast<void>(index);
  static_cast<void>(wanted);
  static_cast<void>(exactly);
#endif
}

// Whether `other` keeps a connection from getting to `level`.
bool InTheWay(State own, State other, int level) {
  if (own.level >= level) return false;
  if (level == SQLITE_LOCK_SHARED) {
    return other.level == SQLITE_LOCK_EXCLUSIVE ||
           other.level == SQLITE_LOCK_PENDING;
  }
  if (level == SQLITE_LOCK_RESERVED) return other.level >= SQLITE_LOCK_RESERVED;
  return other.level != SQLITE_LOCK_NONE;
}

PROVED_TEST(SqliteLockTest, RaiseGivesTheLevelUnlessTheOtherIsInTheWay) {
  State own = AnyState("own level", "own direct");
  State other = AnyState("other level", "other direct");
  int level = static_cast<int>(Any32UpTo("raise to", SQLITE_LOCK_EXCLUSIVE));
  SqliteLocks own_locks = AnyLocksOf(own, "own more");
  SqliteLocks other_locks = AnyLocksOf(other, "other more");
  if (!MayBeTogether(own, other) || Conflict(own_locks, other_locks)) return;
  // What SQLite asks for: SHARED first, and never PENDING.
  if (level == SQLITE_LOCK_NONE || level == SQLITE_LOCK_PENDING) return;
  if (own.level == SQLITE_LOCK_NONE && level != SQLITE_LOCK_SHARED) return;
  Files files;
  files.Lock(0, own_locks);
  files.Lock(1, other_locks);
  SqliteLock lock(files[0]);
  SqliteLockProof::SetLevel(lock, own.level);
  g_sqlite_lock_kernel.may_fail = Either("calls may fail");

  absl::Status raised = lock.Raise(level);

  bool in_the_way = InTheWay(own, other, level);
  State now = {.level = lock.level(),
               .direct = own.level == SQLITE_LOCK_SHARED ||
                         (own.level == SQLITE_LOCK_EXCLUSIVE && own.direct)};
  bool failed = g_sqlite_lock_kernel.failed;
  bool exact =
      !failed && own_locks == LocksOf(own) && other_locks == LocksOf(other);
  if (exact) EXPECT_TRUE(raised.ok() == !in_the_way);
  if (!failed && !raised.ok()) {
    EXPECT_TRUE(bedrock::StatusToErrno(raised) == EAGAIN);
  }
  if (raised.ok()) {
    EXPECT_TRUE(now.level == (own.level > level ? own.level : level));
  } else {
    // PENDING is what a writer that waits for the readers keeps.
    EXPECT_TRUE(now.level == own.level || (own.level == SQLITE_LOCK_RESERVED &&
                                           now.level == SQLITE_LOCK_PENDING));
  }
  EXPECT_TRUE(MayBeTogether(now, other));
  ExpectLocks(0, LocksOf(now), exact);
  ExpectLocks(1, other_locks, true);
  SOMETIMES(raised.ok() && level == SQLITE_LOCK_EXCLUSIVE &&
            own.level == SQLITE_LOCK_SHARED);
  SOMETIMES(raised.ok() && other.level == SQLITE_LOCK_RESERVED);
  SOMETIMES(!raised.ok() && now.level == SQLITE_LOCK_PENDING);
}

PROVED_TEST(SqliteLockTest, LowerGivesUpWhatIsAboveTheLevel) {
  State own = AnyState("own level", "own direct");
  State other = AnyState("other level", "other direct");
  int level = static_cast<int>(Any32UpTo("lower to", SQLITE_LOCK_SHARED));
  SqliteLocks own_locks = AnyLocksOf(own, "own more");
  SqliteLocks other_locks = AnyLocksOf(other, "other more");
  if (!MayBeTogether(own, other) || Conflict(own_locks, other_locks)) return;
  Files files;
  files.Lock(0, own_locks);
  files.Lock(1, other_locks);
  SqliteLock lock(files[0]);
  SqliteLockProof::SetLevel(lock, own.level);
  g_sqlite_lock_kernel.may_fail = Either("calls may fail");

  absl::Status lowered = lock.Lower(level);

  bool failed = g_sqlite_lock_kernel.failed;
  bool exact =
      !failed && own_locks == LocksOf(own) && other_locks == LocksOf(other);
  State now = {.level = lock.level(), .direct = own.direct};
  EXPECT_TRUE(lowered.ok() == !failed);
  if (!failed) {
    EXPECT_TRUE(now.level == (own.level < level ? own.level : level));
  }
  EXPECT_TRUE(now.level <= own.level);
  ExpectLocks(0, LocksOf(now), exact);
  ExpectLocks(1, other_locks, true);
  SOMETIMES(lowered.ok() && own.level == SQLITE_LOCK_EXCLUSIVE &&
            level == SQLITE_LOCK_SHARED);
  SOMETIMES(lowered.ok() && other.level == SQLITE_LOCK_RESERVED);
}

PROVED_TEST(SqliteLockTest, AnyReservedSeesTheOther) {
  State own = AnyState("own level", "own direct");
  State other = AnyState("other level", "other direct");
  SqliteLocks own_locks = AnyLocksOf(own, "own more");
  SqliteLocks other_locks = AnyLocksOf(other, "other more");
  if (!MayBeTogether(own, other) || Conflict(own_locks, other_locks)) return;
  Files files;
  files.Lock(0, own_locks);
  files.Lock(1, other_locks);
  SqliteLock lock(files[0]);
  SqliteLockProof::SetLevel(lock, own.level);
  g_sqlite_lock_kernel.may_fail = Either("calls may fail");

  absl::StatusOr<bool> any = lock.AnyReserved();

  EXPECT_TRUE(any.ok() == !g_sqlite_lock_kernel.failed);
  if (any.ok()) {
    EXPECT_TRUE(*any == (own.level >= SQLITE_LOCK_RESERVED ||
                         other_locks.reserved != F_UNLCK));
  }
  ExpectLocks(0, own_locks, true);
  ExpectLocks(1, other_locks, true);
  SOMETIMES(any.ok() && *any && own.level == SQLITE_LOCK_SHARED);
  SOMETIMES(any.ok() && !*any && other.level == SQLITE_LOCK_SHARED);
}

}  // namespace
}  // namespace co
