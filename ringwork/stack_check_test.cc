// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// CheckStackSwitch with a longjmp that loses a register.
//
// No proof: tried crux-llvm, which has no registers and refuses assembly.
#include "ringwork/stack_check.h"

#include <atomic>
#include <csetjmp>
#include <cstddef>
#include <functional>
#include <future>
#include <latch>
#include <memory>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "bedrock/testonly/wrapper_calls.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/stack.h"
#include "ringwork/stack_switch.h"

namespace co {
namespace {

using ::absl_testing::StatusIs;
using ::testing::Eq;

#if __has_feature(address_sanitizer)
constexpr bool kFramesUseEveryRegister = true;
#else
constexpr bool kFramesUseEveryRegister = false;
#endif
constexpr size_t kBytes = size_t{64} * 1024;

// This thread's.
thread_local int g_jumps = 0;
std::atomic<int> g_jumps_of_all = 0;
// The jump of a thread that loses the register; the first is 1.
int g_loses = 0;

}  // namespace

// longjmp(3), which the linker sends here.
// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves these names
[[noreturn]] void RealLongjmp(std::jmp_buf position,
                              int value) __asm__("__real_longjmp");
[[noreturn]] void WrapLongjmp(std::jmp_buf position,
                              int value) __asm__("__wrap_longjmp");
[[noreturn]] void WrapLongjmp(std::jmp_buf position, int value) {
  // JB_R13 of glibc's jmpbuf-offsets.h for x86-64. Of the registers that a call
  // keeps, Clang takes this one last, so no frame of ours has it in use.
  constexpr int kR13 = 3;
  [[gnu::section("dcfs_wrappers"),
    gnu::used]] static constinit bedrock::WrapperCalls
      calls asm("__dcfs_wrapper_calls_longjmp"){bedrock::WrapperScope::kSuite,
                                                ""};
  ++g_jumps_of_all;
  if (++g_jumps == g_loses) {
    calls.Fired();
    position[0].__jmpbuf[kR13] ^= 1;
  }
  RealLongjmp(position, value);
}
// NOLINTEND(misc-use-internal-linkage)

namespace {

// With a stack of its own.
absl::Status CheckStackSwitch() {
  ASSIGN_OR_RETURN(std::unique_ptr<StackSwitch> stack,
                   StackSwitch::Make(kBytes));
  return CheckStackSwitch(*stack);
}

TEST(StackCheckTest, ALostRegisterIsAnError) {
  if (kFramesUseEveryRegister) {
    GTEST_SKIP() << "the frames of the check put the lost one back";
  }
  // The first jump is out of the new stack, and the second begins the call.
  constexpr int kOutOfTheWait = 3;
  constexpr int kBackToTheWait = 4;
  constexpr int kOutOfTheEnd = 5;
  for (int loses : {kOutOfTheWait, kBackToTheWait, kOutOfTheEnd}) {
    SCOPED_TRACE(loses);
    g_loses = loses;
    g_jumps = 0;
    EXPECT_THAT(CheckStackSwitch(), StatusIs(absl::StatusCode::kInternal));
    EXPECT_THAT(g_jumps, Eq(kOutOfTheEnd));
  }
}

// What came of making a stack once all are ready to.
absl::Status MakeOnce(std::latch &ready) {
  ready.arrive_and_wait();
  return Stack::Make(kBytes).status();
}

// One case, as the program keeps what came of its first stack.
TEST(StackCheckTest, NoStackIsMadeIfAJumpLosesARegister) {
  if (kFramesUseEveryRegister) {
    GTEST_SKIP() << "the frames of the check put the lost one back";
  }
  constexpr int kStacks = 3;
  // Apart from the one out of each new stack.
  constexpr int kJumpsOfOneCheck = 4;
  constexpr int kOutOfTheWait = 3;
  g_loses = kOutOfTheWait;
  g_jumps = 0;
  g_jumps_of_all = 0;

  std::latch start(2);
  std::future<absl::Status> other =
      std::async(std::launch::async, MakeOnce, std::ref(start));
  EXPECT_THAT(MakeOnce(start), StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(other.get(), StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(Stack::Make(kBytes), StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(g_jumps_of_all.load(), Eq(kStacks + kJumpsOfOneCheck));
}

}  // namespace
}  // namespace co
