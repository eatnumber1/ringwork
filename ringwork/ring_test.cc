// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/ring.h"

#include <fcntl.h>
#include <liburing.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proc_file.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::AllOf;
using ::testing::Each;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::Lt;
using ::testing::Not;
using ::testing::Optional;

using Number = absl::StatusOr<int>;

// The call is never what a ring's kernel has to fall back on, so it answers
// what no read does.
constexpr int kCalled = -EXDEV;

Co<Number> Read(int fd, char &byte) {
  co_return co_await OnRing(
      "read",
      [&](RingEntry &entry) {
        io_uring_prep_read(&entry.sqe, fd, &byte, 1, 0);
      },
      [] { return kCalled; });
}

int ErrnoOf(const Number &number) {
  return bedrock::StatusToErrno(number.status());
}

class RingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_THAT(pipe2(pipe_.data(), O_CLOEXEC), Eq(0));
    MakeRing(8);
  }
  ~RingTest() override {
    for (const int fd : pipe_) close(fd);
  }

  void MakeRing(unsigned entries) {
    absl::StatusOr<bedrock::FileDescriptor> wake =
        bedrock::syscalls::eventfd(0);
    ASSERT_THAT(wake, IsOk());
    wake_ = *std::move(wake);
    absl::StatusOr<std::unique_ptr<Ring>> ring =
        Ring::Create(entries, blocking_, wake_, [this] { ++wakes_; });
    ASSERT_THAT(ring, IsOk());
    ring_ = *std::move(ring);
  }

  void Write(std::string_view text) {
    ASSERT_THAT(write(pipe_[1], text.data(), text.size()),
                Eq(static_cast<ssize_t>(text.size())));
  }

  template <typename T>
  void RunToEnd(Request<T> &request) {
    while (!request.result().has_value()) ASSERT_THAT(ring_->RunOnce(), IsOk());
  }

  std::array<int, 2> pipe_ = {-1, -1};
  FakeIo blocking_;
  bedrock::FileDescriptor wake_;
  int wakes_ = 0;
  std::unique_ptr<Ring> ring_;
};

TEST_F(RingTest, AWriteOfAnotherThreadWakesIt) {
  for (const int wakes : {1, 2}) {
    std::thread([this] {
      EXPECT_THAT(bedrock::syscalls::eventfd_write(wake_, 1), IsOk());
    }).join();
    ASSERT_THAT(ring_->RunOnce(), IsOk());
    EXPECT_THAT(wakes_, Eq(wakes));
  }
}

TEST_F(RingTest, ReadsWhatArrivesLater) {
  char byte = 0;
  Request<Number> request(*ring_, Read(pipe_[0], byte));
  request.Start();
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  Write("x");
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(byte, Eq('x'));
}

TEST_F(RingTest, GivesTheErrnoOfTheKernel) {
  char byte = 0;
  Request<Number> request(*ring_, Read(-1, byte));
  request.Start();
  RunToEnd(request);
  EXPECT_THAT(ErrnoOf(*request.result()), Eq(EBADF));
}

TEST_F(RingTest, CancelsAReadThatWouldWaitForever) {
  char byte = 0;
  char other = 0;
  Request<Number> request(*ring_, Read(pipe_[0], byte));
  request.Start();
  // The first is in the kernel when it is cancelled.
  Request<Number> bad(*ring_, Read(-1, other));
  bad.Start();
  RunToEnd(bad);
  ASSERT_THAT(request.result(), Eq(std::nullopt));
  request.Cancel();
  RunToEnd(request);
  EXPECT_THAT(ErrnoOf(*request.result()), Eq(ECANCELED));
}

// Every read waits, so all three cancellations find the ring full.
TEST_F(RingTest, StartsAndCancelsMoreThanTheRingHasRoomFor) {
  MakeRing(1);
  std::array<char, 3> bytes = {};
  auto all = [&]() -> Co<std::tuple<Number, Number, Number>> {
    co_return co_await WhenAll(Read(pipe_[0], bytes[0]),
                               Read(pipe_[0], bytes[1]),
                               Read(pipe_[0], bytes[2]));
  };
  Request<std::tuple<Number, Number, Number>> request(*ring_, all());
  request.Start();
  request.Cancel();
  RunToEnd(request);
  const auto &[first, second, third] = *request.result();
  EXPECT_THAT(ErrnoOf(first), Eq(ECANCELED));
  EXPECT_THAT(ErrnoOf(second), Eq(ECANCELED));
  EXPECT_THAT(ErrnoOf(third), Eq(ECANCELED));
}

TEST_F(RingTest, GivesTheOtherIoWhatHasNoEntry) {
  auto call = []() -> Co<Number> {
    co_return co_await Blocking([] { return 7; });
  };
  Request<Number> request(*ring_, call());
  request.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  blocking_.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(7)));
}

TEST_F(RingTest, GivesTheOtherIoWhatTheKernelDoesNotKnow) {
  auto call = []() -> Co<Number> {
    co_return co_await OnRing(
        "unknown", [](RingEntry &entry) { entry.sqe.opcode = IORING_OP_LAST; },
        [] { return 7; });
  };
  Request<Number> request(*ring_, call());
  request.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  request.Cancel();
  EXPECT_TRUE(blocking_.cancelled(0));
  blocking_.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(7)));
}

// As another library adds one: /dev/null takes any command and answers 0.
TEST_F(RingTest, CarriesACommandOfADriver) {
  absl::StatusOr<bedrock::FileDescriptor> null =
      bedrock::syscalls::openat(bedrock::DirFd::kCwd, "/dev/null", O_RDWR);
  ASSERT_THAT(null, IsOk());
  auto call = [&]() -> Co<Number> {
    co_return co_await OnRing(
        "null command",
        [&](RingEntry &entry) {
          io_uring_prep_rw(IORING_OP_URING_CMD, &entry.sqe, -1, nullptr, 0, 0);
          entry.SetFd(*null);
          std::ranges::fill(entry.command(), std::byte{0xff});
        },
        [] { return -EOPNOTSUPP; });
  };
  Request<Number> request(*ring_, call());
  request.Start();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

// A poll that goes on after each answer has two before the coroutine is
// resumed.
TEST_F(RingTest, FinishesAtTheLastAnswerWithTheFirst) {
  auto poll = [&]() -> Co<Number> {
    co_return co_await OnRing(
        "poll",
        [&](RingEntry &entry) {
          io_uring_prep_poll_multishot(&entry.sqe, pipe_[0], POLLIN);
        },
        [] { return kCalled; });
  };
  Request<Number> request(*ring_, poll());
  request.Start();
  for (int answer = 0; answer < 2; ++answer) {
    Write("x");
    ASSERT_THAT(ring_->RunOnce(), IsOk());
    ASSERT_THAT(request.result(), Eq(std::nullopt));
  }
  request.Cancel();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(Eq(POLLIN))));
}

TEST(RingEntryTest, ACommandFillsTheEntryToItsEnd) {
  RingEntry entry = {};
  std::ranges::fill(entry.command(), std::byte{0xff});
  EXPECT_THAT(entry.rest, Each(Eq(std::byte{0xff})));
  EXPECT_THAT(entry.sqe.cmd[0], Eq(0xff));
  EXPECT_THAT(entry.sqe.splice_fd_in, Eq(0));
}

// A mapping keeps the ring alive, and with it a FUSE connection whose commands
// are on it: after the ring's end, as liburing 2.5 left one of a ring like
// ours, or after a kill of the process, while another task still has its
// memory.
TEST_F(RingTest, LeavesNothingMapped) {
  auto mapped = [] {
    std::ifstream maps("/proc/self/maps");
    return std::string(std::istreambuf_iterator<char>(maps), {});
  };
  EXPECT_THAT(mapped(),
              AllOf(HasSubstr("[stack]"), Not(HasSubstr("[io_uring]"))));
  ring_ = nullptr;
  EXPECT_THAT(mapped(), Not(HasSubstr("[io_uring]")));
}

TEST(RingCreateTest, ItsMemoryGoesWithTheRing) {
  auto pages = []() -> int64_t {
    absl::StatusOr<std::string> sizes =
        bedrock::ReadProcFile("/proc/self/statm");
    if (!sizes.ok()) {
      ADD_FAILURE() << sizes.status();
      return 0;
    }
    int64_t all = 0;
    std::istringstream(*sizes) >> all;
    return all;
  };
  FakeIo blocking;
  absl::StatusOr<bedrock::FileDescriptor> wake = bedrock::syscalls::eventfd(0);
  ASSERT_THAT(wake, IsOk());
  int64_t before = pages();
  ASSERT_THAT(before, Gt(0));
  // chosen: many, so that what else is mapped meanwhile is less than theirs.
  constexpr int kRings = 64;
  for (int i = 0; i < kRings; ++i) {
    ASSERT_THAT(Ring::Create(kRings, blocking, *wake, [] {}), IsOk());
  }
  // Each ring has two pages or more.
  EXPECT_THAT(pages(), Lt(before + kRings));
}

TEST(RingCreateTest, GivesTheErrnoForARingWithoutRoom) {
  FakeIo blocking;
  absl::StatusOr<bedrock::FileDescriptor> wake = bedrock::syscalls::eventfd(0);
  ASSERT_THAT(wake, IsOk());
  EXPECT_THAT(
      bedrock::StatusToErrno(Ring::Create(0, blocking, *wake, [] {}).status()),
      Eq(EINVAL));
}

}  // namespace
}  // namespace co
