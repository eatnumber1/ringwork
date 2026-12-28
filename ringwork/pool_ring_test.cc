// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A ring that gives a pool what it cannot carry out.
#include <liburing.h>
#include <sys/types.h>

#include <cerrno>
#include <memory>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/thread.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/pool.h"
#include "ringwork/ring.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::testing::Eq;
using ::testing::Ne;
using ::testing::Optional;

struct Ran {
  absl::Status on_ring = absl::UnknownError("not run");
  absl::Status in_pool = absl::UnknownError("not run");
  pid_t caller = 0;
  pid_t ended = 0;
};
Co<bool> Both(Ran &ran) {
  auto [on_ring, in_pool] = co_await WhenAll(
      // The call would answer an error: only the ring gives an OK.
      []() -> Co<absl::StatusOr<int>> {
        co_return co_await OnRing(
            "nop", [](RingEntry &entry) { io_uring_prep_nop(&entry.sqe); },
            [] { return -EXDEV; });
      }(),
      [](pid_t &caller) -> Co<absl::StatusOr<int>> {
        co_return co_await Blocking([&] {
          caller = bedrock::syscalls::gettid();
          return 0;
        });
      }(ran.caller));
  ran.on_ring = on_ring.status();
  ran.in_pool = in_pool.status();
  ran.ended = bedrock::syscalls::gettid();
  co_return true;
}

TEST(PoolRingTest, ARingWaitsForItselfAndForThePool) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<bedrock::BlockingPool> pool,
                       bedrock::BlockingPool::Create("pool"));
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor answered,
                       bedrock::syscalls::eventfd(0));
  Inbox inbox([&] {
    EXPECT_THAT(bedrock::syscalls::eventfd_write(answered, 1), IsOk());
  });
  PoolIo blocking(*pool, inbox);
  ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<Ring> ring,
      Ring::Create(8, blocking, answered, [&] { inbox.FinishAnswered(); }));
  // More than once: each wake needs a new watch of the eventfd.
  for (int i = 0; i < 3; ++i) {
    Ran ran;
    Request<bool> request(*ring, Both(ran));
    request.Start();
    while (!request.result().has_value()) {
      ASSERT_THAT(ring->RunOnce(), IsOk());
    }
    EXPECT_THAT(ran.on_ring, IsOk());
    EXPECT_THAT(ran.in_pool, IsOk());
    EXPECT_THAT(ran.caller, Ne(bedrock::syscalls::gettid()));
    EXPECT_THAT(ran.ended, Eq(bedrock::syscalls::gettid()));
  }
}

Co<absl::Status> WaitFor(Event &event) { co_return co_await event.Wait(); }

TEST(PoolRingTest, ARingWaitsForAnEventOfAnotherThread) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<bedrock::BlockingPool> pool,
                       bedrock::BlockingPool::Create("pool"));
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor answered,
                       bedrock::syscalls::eventfd(0));
  Inbox inbox([&] {
    EXPECT_THAT(bedrock::syscalls::eventfd_write(answered, 1), IsOk());
  });
  PoolIo blocking(*pool, inbox);
  ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<Ring> ring,
      Ring::Create(8, blocking, answered, [&] { inbox.FinishAnswered(); }));
  Event event;
  Request<absl::Status> request(*ring, WaitFor(event));
  request.Start();
  EXPECT_FALSE(request.result().has_value());
  ASSERT_OK_AND_ASSIGN(
      bedrock::Thread setter,
      bedrock::Thread::Start({.name = "setter"}, [&] { event.Set(); }));
  while (!request.result().has_value()) ASSERT_THAT(ring->RunOnce(), IsOk());
  EXPECT_THAT(request.result(), Optional(IsOk()));
}

}  // namespace
}  // namespace co
