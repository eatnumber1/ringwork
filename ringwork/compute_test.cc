// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// No proof: none was tried, as these run threads, which crux does not have.
// What the queue itself does is proved and modelled in bedrock.
#include "ringwork/compute.h"

#include <cerrno>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/synchronization/notification.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/compute_line.h"
#include "bedrock/compute_queue.h"
#include "bedrock/status.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Optional;
using ::testing::ResultOf;

constexpr bedrock::ComputeLimits kOneAtATime = {{{.tasks = 1, .bytes = 1},
                                                 {.tasks = 1, .bytes = 1},
                                                 {.tasks = 1, .bytes = 1}}};

Co<absl::Status> InBackground(bedrock::ComputeQueue &queue,
                              absl::FunctionRef<void()> call) {
  co_return co_await Compute(queue, bedrock::Urgency::kBackground, 1, call);
}

void Note(bedrock::Urgency urgency, std::vector<bedrock::Urgency> &order) {
  order.push_back(urgency);
}

void Copy(bool from, bool &to) { to = from; }

class ComputeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(pool_, bedrock::BlockingPool::Create("pool"));
  }

  // The inbox is woken for its first answer only, and no test here has it take
  // any before.
  absl::Notification answered_;
  // Only its inbox is used: a task has an Io of its own.
  FakeIo io_{[this] { answered_.Notify(); }};
  absl_nullable std::unique_ptr<bedrock::BlockingPool> pool_;
};

TEST_F(ComputeTest, OneThatIsCancelledInTheQueueNeverRuns) {
  absl::Notification ends;
  bedrock::ComputeQueue::Task before(bedrock::Urgency::kBackground, 1,
                                     [&] { ends.WaitForNotification(); });
  bedrock::ComputeQueue queue(*pool_, kOneAtATime);
  queue.Submit(before);
  auto call = [] { ADD_FAILURE() << "it was cancelled"; };
  Request<absl::Status> request(io_, InBackground(queue, call));
  request.Start();
  request.Cancel();
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  io_.inbox().FinishAnswered();
  EXPECT_THAT(request.result(),
              Optional(ResultOf(bedrock::StatusToErrno, Eq(ECANCELED))));
  ends.Notify();
}

TEST_F(ComputeTest, TheMoreUrgentGoesFirst) {
  absl::Notification ends;
  bedrock::ComputeQueue::Task before(bedrock::Urgency::kBackground, 1,
                                     [&] { ends.WaitForNotification(); });
  std::vector<bedrock::Urgency> order;
  auto later = [&] { Note(bedrock::Urgency::kBackground, order); };
  auto sooner = [&] { Note(bedrock::Urgency::kAwaited, order); };
  std::optional<bedrock::ComputeQueue> queue(std::in_place, *pool_,
                                             kOneAtATime);
  queue->Submit(before);
  Request<absl::Status> background(io_, InBackground(*queue, later));
  Request<absl::Status> awaited(
      io_, Compute(*queue, bedrock::Urgency::kAwaited, 1, sooner));
  background.Start();
  awaited.Start();
  ends.Notify();
  // Waits for them.
  queue.reset();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(order, ElementsAre(bedrock::Urgency::kAwaited,
                                 bedrock::Urgency::kBackground));
}

TEST_F(ComputeTest, OneWaitsForTheMemoryThatItTakes) {
  constexpr bedrock::ComputeLimit kLimit = {.tasks = 2, .bytes = 2};
  absl::Notification ends;
  bool has_ended = false;
  bedrock::ComputeQueue::Task takes_all(bedrock::Urgency::kBackground, 2, [&] {
    ends.WaitForNotification();
    Copy(true, has_ended);
  });
  // It could not start beside two others.
  bedrock::ComputeQueue::Task ends_it(bedrock::Urgency::kAwaited, 0,
                                      [&] { ends.Notify(); });
  bool had_ended = false;
  auto call = [&] { Copy(has_ended, had_ended); };
  std::optional<bedrock::ComputeQueue> queue(
      std::in_place, *pool_, bedrock::ComputeLimits{kLimit, kLimit, kLimit});
  queue->Submit(takes_all);
  Request<absl::Status> request(io_, InBackground(*queue, call));
  request.Start();
  queue->Submit(ends_it);
  queue.reset();
  io_.inbox().FinishAnswered();
  EXPECT_TRUE(had_ended);
}

// On another thread, or Start would never return.
TEST_F(ComputeTest, OneThatHasBegunRunsToItsEnd) {
  absl::Notification begun;
  absl::Notification ends;
  bedrock::ComputeQueue queue(*pool_, kOneAtATime);
  auto call = [&] {
    begun.Notify();
    ends.WaitForNotification();
  };
  Request<absl::Status> request(io_, InBackground(queue, call));
  request.Start();
  begun.WaitForNotification();
  request.Cancel();
  EXPECT_FALSE(answered_.HasBeenNotified());
  ends.Notify();
  answered_.WaitForNotification();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(request.result(), Optional(IsOk()));
}

}  // namespace
}  // namespace co
