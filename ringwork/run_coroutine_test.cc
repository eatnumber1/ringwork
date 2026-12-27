// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <fcntl.h>
#include <sys/syscall.h>

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <thread>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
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
}

TEST(RunCoroutineTest, LetsACoroutineWaitForTheLockOfMalloc) {
  // The threads share one heap, and so its lock: GLIBC_TUNABLES in the BUILD
  // file.
  std::vector<std::jthread> others;
  others.emplace_back(AllocateOften);
  others.emplace_back(AllocateOften);
  RunToEnd(Allocates());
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
  EXPECT_DEATH(RunToEnd(Sleeps()), "it waited 1 times");
#else
  RunToEnd(Reads());
  RunToEnd(Sleeps());
#endif
}

}  // namespace
}  // namespace co
