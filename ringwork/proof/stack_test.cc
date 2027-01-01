// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A co::Stack for every answer of the kernel to what its call waits for. crux
// has one stack, so its switch is a stand-in (stack_steps.h); gtest runs the
// same with the real one.
//
// Not covered: the switch itself, a stack that can't be made, more than two
// waits, a wait that waits more than once, a cancellation after the first wait,
// and arguments of Await (ringwork/stack_test.cc has one).
#include "ringwork/stack.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/proof/stack_steps.h"
#include "ringwork/stack_wait.h"

namespace co {
namespace {

using ::bedrock::Any32UpTo;
using ::bedrock::Either;

constexpr uint32_t kMaxErrno = 4095;  // include/linux/err.h (Linux v6.18)
constexpr uint32_t kMostWaits = 2;
constexpr size_t kBytes = size_t{64} * 1024;

// A value, or -errno.
int AnyAnswer(const void *absl_nonnull fails, const void *absl_nonnull name) {
  if (Either(fails)) {
    return -1 - static_cast<int>(Any32UpTo(name, kMaxErrno - 1));
  }
  return static_cast<int>(Any32UpTo(name, std::numeric_limits<int>::max()));
}

// What the Io answers.
Co<int> Ask() {
  absl::StatusOr<int> answer = co_await Blocking([] { return 0; });
  co_return answer.ok() ? *answer : -bedrock::StatusToErrno(answer.status());
}

// Holds the one operation that is asked for at a time.
class OneAtATime final : public Io {
 public:
  std::optional<int> Submit(Operation &operation) override {
    EXPECT_TRUE(operation_ == nullptr);
    operation_ = &operation;
    return std::nullopt;
  }
  void Cancel(Operation & /*operation*/) override { cancelled_ = true; }
  // Nothing here is answered by another thread.
  Inbox &inbox() override { __builtin_trap(); }

  bool waits() const { return operation_ != nullptr; }
  bool cancelled() const { return cancelled_; }
  void Finish(int result) {
    Operation *operation = operation_;
    operation_ = nullptr;
    cancelled_ = false;
    operation->Finish(result);
  }

 private:
  Operation *absl_nullable operation_ = nullptr;
  bool cancelled_ = false;
};

// Answers at once.
class AtOnce final : public Io {
 public:
  explicit AtOnce(std::array<int, kMostWaits> answers) : answers_(answers) {}
  std::optional<int> Submit(Operation & /*operation*/) override {
    return answers_.at(asked_++ % kMostWaits);
  }
  void Cancel(Operation & /*operation*/) override {}
  Inbox &inbox() override { __builtin_trap(); }

 private:
  std::array<int, kMostWaits> answers_;
  size_t asked_ = 0;
};

class AskOnce final : public StackWait {
 public:
  Co<Done> Do() override {
    answer_ = co_await Ask();
    ++answers_;
    co_return Done();
  }
  int answers() const { return answers_; }
  int answer() const { return answer_; }

 private:
  // No optional: crux refuses the look at an empty one that clang makes.
  int answers_ = 0;
  int answer_ = 0;
};

// A call that waits as often as asked, and then ends.
struct Waits {
  Stack &stack;
  uint32_t waits;
  std::array<AskOnce, kMostWaits> asks = {};
  uint32_t begun = 0;
  bool ended = false;

  void Call() {
    if (g_one_stack != nullptr) {
      Step();
      return;
    }
    while (begun < waits) StackProof::Wait(stack, asks.at(begun++));
    ended = true;
  }

 private:
  // The same up to the next wait, or the end.
  void Step() {
    if (begun < waits) {
      StackProof::Wait(stack, asks.at(begun++));
      return;
    }
    ended = true;
    StackProof::End(stack);
  }
};

// The coroutine awaits each wait of the call once, in turn, and the call goes
// on only after that.
void ProveRun(bool cancel) {
  absl::StatusOr<std::unique_ptr<Stack>> made = Stack::Make(kBytes);
  EXPECT_TRUE(made.ok());
  Waits waits = {.stack = **made, .waits = Any32UpTo("waits", kMostWaits)};
  g_stack_coroutine = nullptr;
  auto call = [&] { waits.Call(); };
  OneAtATime io;
  Request<absl::Status> request(io, waits.stack.Run(call));
  request.Start();
  // A cancelled request asks for nothing any more.
  uint32_t asked = cancel && waits.waits > 1 ? 1 : waits.waits;
  for (uint32_t i = 0; i < asked; ++i) {
    EXPECT_TRUE(io.waits());
    if (!io.waits()) return;
    EXPECT_TRUE(waits.begun == i + 1);
    EXPECT_FALSE(waits.ended);
    EXPECT_TRUE(waits.asks.at(i).answers() == 0);
    EXPECT_FALSE(request.result().has_value());
    if (cancel) {
      request.Cancel();
      EXPECT_TRUE(io.cancelled());
    }
    int answer = AnyAnswer("answer fails", "answer");
    io.Finish(answer);
    EXPECT_TRUE(waits.asks.at(i).answers() == 1);
    EXPECT_TRUE(waits.asks.at(i).answer() == answer);
  }
  for (uint32_t i = asked; i < waits.waits; ++i) {
    EXPECT_TRUE(waits.asks.at(i).answers() == 1);
    EXPECT_TRUE(waits.asks.at(i).answer() == -ECANCELED);
  }
  EXPECT_TRUE(waits.ended);
  EXPECT_FALSE(io.waits());
  EXPECT_TRUE(request.result() == absl::OkStatus());
  SOMETIMES(waits.waits == 0);
  SOMETIMES(waits.waits == kMostWaits);
}
PROVED_TEST(StackProofTest, TheCallGoesOnAfterItsWait) { ProveRun(false); }
PROVED_TEST(StackProofTest, ACancelledCallRunsToItsEnd) { ProveRun(true); }

// Await gives the call what the wait gave, each time.
PROVED_TEST(StackProofTest, AwaitGivesWhatTheWaitGave) {
  absl::StatusOr<std::unique_ptr<Stack>> made = Stack::Make(kBytes);
  EXPECT_TRUE(made.ok());
  Stack &stack = **made;
  std::array<int, kMostWaits> answers = {AnyAnswer("first fails", "first"),
                                         AnyAnswer("second fails", "second")};
  std::array<int, kMostWaits> got = {};
  AtOnce io(answers);
  auto call = [&] {
    for (int &one : got) one = stack.Await(Ask);
    if (g_one_stack != nullptr) StackProof::End(stack);
  };
  // What Run does with a wait, by the other proof.
  auto coroutine = [&] {
    StackWait *wait = StackProof::WaitOf(stack);
    if (wait == nullptr) return false;
    Request<StackWait::Done> request(io, wait->Do());
    request.Start();
    EXPECT_TRUE(request.result().has_value());
    return true;
  };
  absl::FunctionRef<bool()> coroutine_ref = coroutine;
  g_stack_coroutine = &coroutine_ref;
  Request<absl::Status> request(io, stack.Run(call));
  request.Start();
  EXPECT_TRUE(request.result().has_value());
  EXPECT_TRUE(got == answers);
  SOMETIMES(got[0] < 0 && got[1] > 0);
}

}  // namespace
}  // namespace co
