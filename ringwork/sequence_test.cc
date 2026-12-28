// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// No proof: that of one turn, passed or cancelled first, was tried. crux-llvm
// cannot run absl::Mutex, which the inbox has, as its memory comes from
// sysconf(3).
#include "ringwork/sequence.h"

#include <cerrno>
#include <cstdint>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/status_macros.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::ResultOf;

class SequenceTest : public ::testing::Test {
 protected:
  // Notes `turn` when it comes.
  Co<absl::Status> Take(uint64_t turn) {
    absl::Status status = co_await sequence_.Wait(turn);
    if (status.ok()) taken_.push_back(turn);
    co_return status;
  }

  Co<absl::Status> TakeAndPass() {
    CO_RETURN_IF_ERROR(co_await sequence_.Wait(0));
    sequence_.Pass();
    co_return absl::OkStatus();
  }

  // Only its inbox is used: a wait has an Io of its own.
  FakeIo io_;
  Sequence sequence_;
  std::vector<uint64_t> taken_;
};

// A coroutine may pass, too. With --config=rtsan one that blocks its thread
// ends the test, and so would this one: writing may block.
TEST_F(SequenceTest, EachGoesOnInItsTurn) {
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor woken,
                       bedrock::syscalls::eventfd(0));
  FakeIo io([&] {
    constexpr uint64_t kOne = 1;
    EXPECT_THAT(bedrock::syscalls::write(woken, &kOne, sizeof(kOne)),
                IsOkAndHolds(sizeof(kOne)));
  });
  Request<absl::Status> last(io, Take(2));
  Request<absl::Status> next(io, Take(1));
  Request<absl::Status> first(io, TakeAndPass());
  last.Start();
  next.Start();
  first.Start();
  EXPECT_THAT(first.result(), Optional(IsOk()));
  EXPECT_THAT(taken_, IsEmpty());
  io.inbox().FinishAnswered();
  EXPECT_THAT(taken_, ElementsAre(1));
  sequence_.Pass();
  io.inbox().FinishAnswered();
  EXPECT_THAT(taken_, ElementsAre(1, 2));
}

// Otherwise one of them would wait for ever.
TEST_F(SequenceTest, ATurnIsOfOneAlone) {
  Request<absl::Status> first(io_, Take(1));
  Request<absl::Status> second(io_, Take(1));
  first.Start();
  second.Start();
  EXPECT_THAT(second.result(),
              Optional(ResultOf(bedrock::StatusToErrno, Eq(EINVAL))));
  sequence_.Pass();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(first.result(), Optional(IsOk()));
}

TEST_F(SequenceTest, OneThatCancelsWaitsNoLonger) {
  Request<absl::Status> request(io_, Take(1));
  request.Start();
  request.Cancel();
  sequence_.Pass();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(request.result(),
              Optional(ResultOf(bedrock::StatusToErrno, Eq(ECANCELED))));
  EXPECT_THAT(taken_, IsEmpty());
}

TEST_F(SequenceTest, ACancellationAfterPassIsTooLate) {
  Request<absl::Status> request(io_, Take(1));
  request.Start();
  sequence_.Pass();
  request.Cancel();
  io_.inbox().FinishAnswered();
  EXPECT_THAT(request.result(), Optional(IsOk()));
}

}  // namespace
}  // namespace co
