// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/event.h"

#include <cerrno>
#include <optional>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/synchronization/notification.h"
#include "bedrock/status.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/thread.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::testing::Eq;
using ::testing::Optional;
using ::testing::ResultOf;

Co<absl::Status> WaitFor(Event &event) { co_return co_await event.Wait(); }

class EventTest : public ::testing::Test {
 protected:
  int wakes_ = 0;
  // Only its inbox is used: an event has an Io of its own.
  FakeIo io_{[this] { ++wakes_; }};
  Event event_;
};

TEST_F(EventTest, LetsAllThatWaitGoOn) {
  Request<absl::Status> one(io_, WaitFor(event_));
  Request<absl::Status> other(io_, WaitFor(event_));
  one.Start();
  other.Start();
  EXPECT_THAT(wakes_, Eq(0));
  event_.Set();
  // Set runs no coroutine: that is for the inbox's thread, woken once.
  EXPECT_THAT(wakes_, Eq(1));
  EXPECT_THAT(one.result(), Eq(std::nullopt));
  io_.inbox().FinishAnswered();
  EXPECT_THAT(one.result(), Optional(IsOk()));
  EXPECT_THAT(other.result(), Optional(IsOk()));
}

TEST_F(EventTest, HoldsNobodyUpOnceSet) {
  event_.Set();
  event_.Set();
  Request<absl::Status> request(io_, WaitFor(event_));
  request.Start();
  EXPECT_THAT(request.result(), Optional(IsOk()));
  EXPECT_THAT(wakes_, Eq(0));
}

TEST_F(EventTest, ACancelledWaitEndsAndTheOthersStay) {
  Request<absl::Status> cancelled(io_, WaitFor(event_));
  Request<absl::Status> other(io_, WaitFor(event_));
  cancelled.Start();
  other.Start();
  cancelled.Cancel();
  EXPECT_THAT(cancelled.result(), Eq(std::nullopt));
  io_.inbox().FinishAnswered();
  EXPECT_THAT(cancelled.result(),
              Optional(ResultOf(bedrock::StatusToErrno, Eq(ECANCELED))));
  EXPECT_THAT(other.result(), Eq(std::nullopt));
  event_.Set();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(other.result(), Optional(IsOk()));
}

TEST_F(EventTest, ACancellationAfterSetIsTooLate) {
  Request<absl::Status> request(io_, WaitFor(event_));
  request.Start();
  event_.Set();
  request.Cancel();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(request.result(), Optional(IsOk()));
}

// So often, because Set meets the other thread at another place each time.
constexpr int kRounds = 200;

// Waits on a thread of its own, and gives how that ended.
absl::Status WaitHere(Event &event, bool cancel, absl::Notification &started) {
  absl::Notification woken;
  // Woken once: there is one answer.
  FakeIo io([&] { woken.Notify(); });
  Request<absl::Status> request(io, WaitFor(event));
  started.Notify();
  request.Start();
  if (cancel) request.Cancel();
  if (!request.result().has_value()) {
    woken.WaitForNotification();
    io.inbox().FinishAnswered();
  }
  return request.result().value_or(absl::InternalError("It did not end"));
}

// What ThreadSanitizer looks at: a wait, its cancellation and Set on different
// threads, and a plain variable that Set publishes.
TEST(EventThreadsTest, CrossesThreads) {
  for (int i = 0; i < kRounds; ++i) {
    bool cancel = i % 2 == 0;
    Event event;
    int published = 0;
    absl::Notification started;
    ASSERT_OK_AND_ASSIGN(
        bedrock::Thread waiter, bedrock::Thread::Start({.name = "waiter"}, [&] {
          absl::Status ended = WaitHere(event, cancel, started);
          if (ended.ok()) {
            EXPECT_THAT(published, Eq(1));
          } else {
            EXPECT_THAT(cancel, Eq(true));
            EXPECT_THAT(bedrock::StatusToErrno(ended), Eq(ECANCELED));
          }
        }));
    started.WaitForNotification();
    published = 1;
    event.Set();
  }
}

}  // namespace
}  // namespace co
