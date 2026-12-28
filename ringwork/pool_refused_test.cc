// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A pool that gets one thread and no more, so that a second call waits for the
// first. Not a proof, because crux runs one thread.
#include <atomic>
#include <cerrno>
#include <memory>
#include <optional>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/blocking_counter.h"
#include "absl/synchronization/notification.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/status.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/wrapper_calls.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/pool.h"

namespace co {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;
using ::testing::Optional;
using ::testing::ResultOf;

using Number = absl::StatusOr<int>;

std::atomic<int> g_threads = 0;

}  // namespace

// bedrock::syscalls::unshare, which the linker sends here. A thread that gets
// no umask of its own is one that the pool does without.
absl::Status FakeUnshare(int flags) __asm__(
    "__wrap__ZN7bedrock8syscalls7unshareEi");
absl::Status FakeUnshare(int) {
  [[gnu::section("dcfs_wrappers"),
    gnu::used]] static constinit bedrock::WrapperCalls
      calls asm("__dcfs_wrapper_calls__ZN7bedrock8syscalls7unshareEi"){
          bedrock::WrapperScope::kSuite, ""};
  calls.Fired();
  if (++g_threads == 1) return absl::OkStatus();
  return bedrock::ErrnoToStatus(ENOMEM, "unshare");
}

namespace {

Co<Number> Call(absl::FunctionRef<int()> call) {
  co_return co_await Blocking(call);
}

int ErrnoOf(const Number &number) {
  return bedrock::StatusToErrno(number.status());
}

TEST(PoolRefusedTest, ACancelledCallThatHasNotBegunNeverRuns) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<bedrock::BlockingPool> pool,
                       bedrock::BlockingPool::Create("pool"));
  // One wake for each: the first is taken before the second comes.
  absl::BlockingCounter answers(2);
  Inbox inbox([&] { answers.DecrementCount(); });
  PoolIo io(*pool, inbox);
  absl::Notification begun;
  absl::Notification go_on;
  auto wait = [&] {
    begun.Notify();
    go_on.WaitForNotification();
    return 1;
  };
  absl::Notification ran;
  auto run = [&] {
    ran.Notify();
    return 0;
  };
  Request<Number> first(io, Call(wait));
  Request<Number> second(io, Call(run));
  first.Start();
  begun.WaitForNotification();
  second.Start();
  second.Cancel();
  // Not inside Cancel.
  EXPECT_THAT(second.result(), Eq(std::nullopt));
  // The only thread is still in the first call.
  inbox.FinishAnswered();
  EXPECT_THAT(second.result(), Optional(ResultOf(ErrnoOf, Eq(ECANCELED))));
  go_on.Notify();
  answers.Wait();
  inbox.FinishAnswered();
  EXPECT_THAT(first.result(), Optional(IsOkAndHolds(1)));
  EXPECT_FALSE(ran.HasBeenNotified());
}

}  // namespace
}  // namespace co
