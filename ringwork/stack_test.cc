// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Tests of a co::Stack with the real switch: glibc, the guard page and what the
// sanitizers are told. What the code around the switch and the switch's own do
// is proved (ringwork/proof/stack_test.cc and stack_switch_proof_test.cc).
//
// No proof: tried crux-llvm, split-dfs, on one call of Run. It stops at glibc's
// _setjmp, with "No implementation or override found for pointer", and it has
// no stack pointer to set.
#include "ringwork/stack.h"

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
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/stack_check.h"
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

void DoNotWait(int answer, std::vector<int> &got) { got.push_back(answer); }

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

TEST_F(StackTest, ACallThatDoesNotWaitEndsAtOnce) {
  std::vector<int> got;
  for (int i : {1, 2}) {
    auto request_call = [&] { DoNotWait(i, got); };
    Request<absl::Status> request(io_, stack_->Run(request_call));
    request.Start();
    EXPECT_THAT(request.result(), Optional(IsOk()));
  }
  EXPECT_THAT(got, ElementsAre(1, 2));
}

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
}

TEST_F(StackTest, ACancelledCallRunsToItsEnd) {
  std::vector<int> got;
  auto request_call = [&] { WaitTwice(*stack_, 1, got); };
  Request<absl::Status> request(io_, stack_->Run(request_call));
  request.Start();
  request.Cancel();
  io_.FinishWith(0, -ECANCELED);
  EXPECT_THAT(got, ElementsAre(-ECANCELED, -ECANCELED));
  EXPECT_THAT(request.result(), Optional(IsOk()));
}

TEST_F(StackTest, OneThatIsTooLargeIsAnError) {
  constexpr size_t kMoreThanAnAddressSpace = size_t{1} << 62;
  EXPECT_THAT(
      bedrock::StatusToErrno(Stack::Make(kMoreThanAnAddressSpace).status()),
      Eq(ENOMEM));
}

TEST_F(StackTest, ItIsThereForAnotherThreadOnceACallHasEnded) {
  std::vector<int> got;
  io_.FinishAtOnce();
  auto request_call = [&] { WaitTwice(*stack_, 1, got); };
  Request<absl::Status> request(io_, stack_->Run(request_call));
  request.Start();
  std::thread([&] {
    FakeIo io;
    io.FinishAtOnce();
    auto next_call = [&] { WaitTwice(*stack_, 2, got); };
    Request<absl::Status> next(io, stack_->Run(next_call));
    next.Start();
  }).join();
  EXPECT_THAT(got, ElementsAre(1, 2, 2, 3));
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

constexpr size_t kFrame = 1024;

// NOLINTNEXTLINE(misc-no-recursion): it is to use up the stack
size_t Deep(const volatile std::byte &above, size_t left) {
  volatile std::byte here[kFrame];
  here[0] = above;
  return left == 0 ? 0 : Deep(here[0], left - 1) + 1;
}

TEST_F(StackDeathTest, ACallThatIsTooDeepEndsTheProgram) {
  auto request_call = [] {
    volatile std::byte top{};
    Deep(top, kBytes / kFrame);
  };
  Request<absl::Status> request(io_, stack_->Run(request_call));
  // The braces are missing in gtest's macro.
  // NOLINTNEXTLINE(readability-inconsistent-ifelse-braces)
  EXPECT_DEATH(request.Start(), "");
}

}  // namespace
}  // namespace co
