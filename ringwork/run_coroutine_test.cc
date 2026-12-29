// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/log/check.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;
using ::testing::Optional;

using Size = absl::StatusOr<size_t>;

// A read that a coroutine reaches through an ordinary function.
Size ReadAByte() {
  ASSIGN_OR_RETURN(
      bedrock::FileDescriptor zeros,
      bedrock::syscalls::openat(bedrock::DirFd::kCwd, "/dev/zero", O_RDONLY));
  char byte = 1;
  return bedrock::syscalls::read(zeros, &byte, 1);
}
Co<Size> Reads() { co_return ReadAByte(); }

// By its number, which no sanitizer sees.
void SleepAWhile() {
  constexpr timespec kAWhile = {.tv_sec = 0, .tv_nsec = 1'000'000};
  int64_t result = SYS_nanosleep;
  __asm__ volatile("syscall"
                   : "+a"(result)
                   : "D"(&kAWhile), "S"(nullptr)
                   : "rcx", "r11", "memory");
}
Co<Size> Sleeps() {
  SleepAWhile();
  co_return 1;
}

Co<Size> SleepsAndReadsOnPurpose() {
  co_return bedrock::BlockOnPurpose("a test of the exemption", [] {
    SleepAWhile();
    return ReadAByte();
  });
}

// A page of a file that is mapped, and not in memory.
class PageOnDisk {
 public:
  static constexpr size_t kSize = 4096;

  PageOnDisk() {
    std::string pattern = absl::StrCat(::testing::TempDir(), "/page.XXXXXX");
    absl::StatusOr<bedrock::FileDescriptor> file =
        bedrock::syscalls::mkstemp(pattern);
    CHECK_OK(file);
    std::string bytes(kSize, '\1');
    CHECK_OK(bedrock::syscalls::pwrite(*file, bytes.data(), kSize, 0));
    CHECK_OK(bedrock::syscalls::fsync(*file));
    CHECK_OK(
        bedrock::syscalls::posix_fadvise(*file, 0, 0, POSIX_FADV_DONTNEED));
    absl::StatusOr<void *> memory = bedrock::syscalls::mmap(
        nullptr, kSize, PROT_READ, MAP_PRIVATE, *file, 0);
    CHECK_OK(memory);
    memory_ = *memory;
  }
  PageOnDisk(const PageOnDisk &) = delete;
  PageOnDisk &operator=(const PageOnDisk &) = delete;
  PageOnDisk(PageOnDisk &&) = delete;
  PageOnDisk &operator=(PageOnDisk &&) = delete;
  ~PageOnDisk() { CHECK_OK(bedrock::syscalls::munmap(memory_, kSize)); }

  // Its first byte, which is 1.
  size_t First() const {
    return *static_cast<const volatile unsigned char *>(memory_);
  }

 private:
  void *absl_nonnull memory_;
};
Co<Size> ReadsAPage(const PageOnDisk *absl_nonnull page) {
  co_return page->First();
}

// Of a size that malloc keeps no block of for the thread, so that each takes
// its lock.
void AllocateOften() {
  constexpr size_t kTimes = 20'000;
  constexpr size_t kSize = 5'000;
  for (size_t i = 0; i < kTimes; ++i) {
    std::vector<char> block(kSize);
    // Keeps the compiler from leaving the block out.
    __asm__ volatile("" : : "r"(block.data()) : "memory");
  }
}
Co<Size> Allocates() {
  AllocateOften();
  co_return 1;
}

// Each takes the spin lock that a build without NDEBUG has over all of them.
void LockMutexesOften() {
  constexpr size_t kTimes = 20'000;
  for (size_t i = 0; i < kTimes; ++i) {
    absl::Mutex mutex;
    bedrock::BlockOnPurpose("nobody else has it",
                            [&] { absl::MutexLock lock(mutex); });
  }
}
Co<Size> LocksMutexes() {
  LockMutexesOften();
  co_return 1;
}

// A static whose first use takes a while.
size_t SlowStatic(absl::Notification &begun) {
  static size_t made = [&] {
    begun.Notify();
    SleepAWhile();
    return size_t{1};
  }();
  return made;
}
Co<Size> UsesSlowStatic(absl::Notification *absl_nonnull unused) {
  co_return SlowStatic(*unused);
}

void RunToEnd(Co<Size> task) {
  FakeIo io;
  Request<Size> request(io, Co<Size>(task.Release()));
  request.Start();
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(Eq(1))));
}

TEST(RunCoroutineTest, LetsACoroutineAllocateAndBlockWhereItSaysSo) {
  RunToEnd(Allocates());
  RunToEnd(SleepsAndReadsOnPurpose());
  PageOnDisk page;
  RunToEnd(ReadsAPage(&page));
}

TEST(RunCoroutineTest, LetsACoroutineWaitForTheLockOfMalloc) {
  // The threads share one heap, and so its lock: GLIBC_TUNABLES in the BUILD
  // file.
  std::vector<std::jthread> others;
  others.emplace_back(AllocateOften);
  others.emplace_back(AllocateOften);
  RunToEnd(Allocates());
  // And for the lock that absl has over its mutexes.
  others.emplace_back(LockMutexesOften);
  others.emplace_back(LockMutexesOften);
  RunToEnd(LocksMutexes());
}

TEST(RunCoroutineTest, LetsACoroutineWaitForAStaticThatAnotherThreadMakes) {
  absl::Notification begun;
  std::jthread maker([&] { SlowStatic(begun); });
  begun.WaitForNotification();
  RunToEnd(UsesSlowStatic(&begun));
}

TEST(RunCoroutineDeathTest, SeesOneThatBlocks) {
#if __has_feature(realtime_sanitizer)
  EXPECT_DEATH(RunToEnd(Reads()), "unsafe function `openat");
  auto sleep = [] {
    // Has the page faults, which the wait would be taken for.
    RunToEnd(SleepsAndReadsOnPurpose());
    RunToEnd(Sleeps());
  };
  EXPECT_DEATH(sleep(), "it waited 1 times");
#else
  RunToEnd(Reads());
  RunToEnd(Sleeps());
#endif
}

}  // namespace
}  // namespace co
