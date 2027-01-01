// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Tests of a co::Stack with the real switch: glibc, the guard page and what the
// sanitizers are told. What the code around the switch and the switch's own do
// is proved (ringwork/proof/stack_test.cc and stack_switch_proof_test.cc).
//
// No proof: tried crux-llvm, split-dfs, on one call of Run. It stops at glibc's
// _setjmp, with "No implementation or override found for pointer", and it has
// no stack pointer to set.
#include "ringwork/stack.h"

#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/stack_check.h"
#include "ringwork/stack_switch.h"
#include "ringwork/status_macros.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Optional;

constexpr size_t kBytes = size_t{64} * 1024;

Co<absl::StatusOr<int>> Answer(int answer) {
  co_return co_await Blocking([&] { return answer; });
}

// Two waits below a frame that has something to destroy.
void WaitTwice(Stack &stack, int first, std::vector<int> &got) {
  std::vector<int> kept = {first, first + 1};
  for (int answer : kept) {
    absl::StatusOr<int> result = stack.Await(Answer, answer);
    got.push_back(result.ok() ? *result
                              : -bedrock::StatusToErrno(result.status()));
  }
}

class StackTest : public ::testing::Test {
 protected:
  void SetUp() override {
    absl::StatusOr<std::unique_ptr<Stack>> stack = Stack::Make(kBytes);
    ASSERT_THAT(stack, IsOk());
    stack_ = *std::move(stack);
    // Rounded up to a page would be too few for a build of a sanitizer.
    absl::StatusOr<std::unique_ptr<Stack>> other = Stack::Make(kBytes - 1);
    ASSERT_THAT(other, IsOk());
    other_ = *std::move(other);
  }
  FakeIo io_;
  absl_nullable std::unique_ptr<Stack> stack_;
  absl_nullable std::unique_ptr<Stack> other_;
};

// Then the next call, on another thread.
TEST_F(StackTest, CallsWaitInTheMiddleOfEachOther) {
  std::vector<int> got;
  std::vector<int> got_too;
  auto request_call = [&] { WaitTwice(*stack_, 1, got); };
  Request<absl::Status> request(io_, stack_->Run(request_call));
  auto another_call = [&] { WaitTwice(*other_, 2, got_too); };
  Request<absl::Status> another(io_, other_->Run(another_call));
  request.Start();
  another.Start();
  ASSERT_THAT(io_.in_flight(), Eq(2));
  io_.Finish(1);
  io_.Finish(0);
  EXPECT_THAT(got, ElementsAre(1));
  EXPECT_THAT(got_too, ElementsAre(2));
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  io_.Finish(1);
  io_.Finish(0);
  EXPECT_THAT(got, ElementsAre(1, 2));
  EXPECT_THAT(got_too, ElementsAre(2, 3));
  EXPECT_THAT(request.result(), Optional(IsOk()));
  EXPECT_THAT(another.result(), Optional(IsOk()));

  std::thread([&] {
    FakeIo io;
    io.FinishAtOnce();
    auto next_call = [&] { WaitTwice(*stack_, 2, got); };
    Request<absl::Status> next(io, stack_->Run(next_call));
    next.Start();
  }).join();
  EXPECT_THAT(got, ElementsAre(1, 2, 2, 3));
}

// As a transaction does whose body makes calls of its own.
TEST_F(StackTest, ACallRunsOnTopOfTheOneThatAwaitsIt) {
  std::vector<int> got;
  auto inner = [&] { WaitTwice(*stack_, 1, got); };
  // It outlives its coroutine: Await waits for that.
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines): so
  auto run_inner = [&]() -> Co<absl::Status> {
    CO_RETURN_IF_ERROR(co_await stack_->Run(inner));
    got.push_back(0);
    co_return co_await stack_->Run(inner);
  };
  auto outer = [&] {
    got.push_back(stack_->Await(run_inner).ok() ? 0 : -1);
    WaitTwice(*stack_, 2, got);
  };
  Request<absl::Status> request(io_, stack_->Run(outer));
  request.Start();
  while (!request.result().has_value()) {
    ASSERT_THAT(io_.in_flight(), Eq(1));
    io_.Finish(0);
  }
  EXPECT_THAT(request.result(), Optional(IsOk()));
  EXPECT_THAT(got, ElementsAre(1, 2, 0, 1, 2, 0, 2, 3));
}

TEST_F(StackTest, OneThatIsTooLargeIsAnError) {
  constexpr size_t kMoreThanAnAddressSpace = (size_t{1} << 62) + kBytes;
  EXPECT_THAT(
      bedrock::StatusToErrno(Stack::Make(kMoreThanAnAddressSpace).status()),
      Eq(ENOMEM));
}

// With a stack of its own.
absl::Status CheckStackSwitch() {
  ASSIGN_OR_RETURN(std::unique_ptr<StackSwitch> stack,
                   StackSwitch::Make(kBytes));
  return CheckStackSwitch(*stack);
}

TEST_F(StackTest, ThisGlibcSwitchesAsItNeeds) {
  EXPECT_THAT(CheckStackSwitch(), IsOk());
}

// Each loses one register, as a longjmp that forgot it would.
[[gnu::naked]] void LosesRbx(void *absl_nonnull /*argument*/) {
  __asm__("xor %ebx, %ebx; ret");
}
[[gnu::naked]] void LosesRbp(void *absl_nonnull /*argument*/) {
  __asm__("xor %ebp, %ebp; ret");
}
[[gnu::naked]] void LosesR12(void *absl_nonnull /*argument*/) {
  __asm__("xor %r12d, %r12d; ret");
}
[[gnu::naked]] void LosesR13(void *absl_nonnull /*argument*/) {
  __asm__("xor %r13d, %r13d; ret");
}
[[gnu::naked]] void LosesR14(void *absl_nonnull /*argument*/) {
  __asm__("xor %r14d, %r14d; ret");
}
[[gnu::naked]] void LosesR15(void *absl_nonnull /*argument*/) {
  __asm__("xor %r15d, %r15d; ret");
}
[[gnu::naked]] void LosesNone(void *absl_nonnull /*argument*/) {
  __asm__("ret");
}

TEST(StackCheckTest, NoticesEachRegisterThatIsLost) {
  constexpr uint64_t kMark = 0x1122334455667788;
  int argument = 0;
  EXPECT_THAT(KeepsRegisters(kMark, reinterpret_cast<const void *>(LosesNone),
                             &argument),
              Eq(kMark));
  EXPECT_THAT(KeepsRegisters(kMark, reinterpret_cast<const void *>(LosesRbx),
                             &argument),
              Eq(0));
  EXPECT_THAT(KeepsRegisters(kMark, reinterpret_cast<const void *>(LosesRbp),
                             &argument),
              Eq(0));
  EXPECT_THAT(KeepsRegisters(kMark, reinterpret_cast<const void *>(LosesR12),
                             &argument),
              Eq(0));
  EXPECT_THAT(KeepsRegisters(kMark, reinterpret_cast<const void *>(LosesR13),
                             &argument),
              Eq(0));
  EXPECT_THAT(KeepsRegisters(kMark, reinterpret_cast<const void *>(LosesR14),
                             &argument),
              Eq(0));
  EXPECT_THAT(KeepsRegisters(kMark, reinterpret_cast<const void *>(LosesR15),
                             &argument),
              Eq(0));
}

using StackDeathTest = StackTest;

// Writes `below` bytes below a stack of kBytes, whose first frames are in its
// topmost page.
void WriteBelowTheStack(size_t below) {
  auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
  // Not the address of a variable, which a sanitizer may put elsewhere.
  auto here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
  uintptr_t end = ((here / page) + 1) * page;
  // NOLINTNEXTLINE(performance-no-int-to-ptr): no object is there
  *reinterpret_cast<volatile std::byte *>(end - kBytes - below) = std::byte{};
}

TEST_F(StackDeathTest, ACallThatIsTooDeepEndsTheProgram) {
  for (size_t below : {size_t{1}, size_t{60} << 10}) {
    SCOPED_TRACE(below);
    auto request_call = [&] { WriteBelowTheStack(below); };
    Request<absl::Status> request(io_, stack_->Run(request_call));
    // The braces are missing in gtest's macro.
    // NOLINTNEXTLINE(readability-inconsistent-ifelse-braces)
    EXPECT_DEATH(request.Start(), "");
  }
}

}  // namespace
}  // namespace co
