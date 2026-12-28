// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Which Io a system gets. No proof: none was tried, as the kernel decides it,
// and a stand-in for the kernel would only repeat what this expects. So this
// runs on a system with an io_uring and on one without (BUILD.bazel).
#include "ringwork/make_loop_io.h"

#include <sys/socket.h>

#include <cerrno>
#include <cstddef>
#include <memory>

#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/notification.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/loop_io.h"
#include "ringwork/ring.h"
#include "ringwork/syscalls.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::bedrock::FileDescriptor;
using ::testing::Eq;
using ::testing::Optional;

constexpr unsigned kEntries = 8;

TEST(MakeLoopIoTest, ReadsWithARingOrWithoutOne) {
  ASSERT_OK_AND_ASSIGN(FileDescriptor wake, bedrock::syscalls::eventfd(0));
  ASSERT_OK_AND_ASSIGN(auto sockets, bedrock::syscalls::socketpair(
                                         AF_UNIX, SOCK_STREAM, 0));
  auto &[out, in] = sockets;
  FakeIo blocking;
  absl::Notification woken;
  ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<LoopIo> io,
      MakeLoopIo(kEntries, blocking, wake, [&] { woken.Notify(); }));
  absl::StatusOr<std::unique_ptr<Ring>> ring =
      Ring::Create(kEntries, blocking, wake, [] {});
  EXPECT_THAT(dynamic_cast<Ring *>(io.get()) != nullptr, Eq(ring.ok()));

  char byte = 0;
  Request<absl::StatusOr<size_t>> request(*io, syscalls::read(out, &byte, 1));
  request.Start();
  ASSERT_THAT(bedrock::syscalls::eventfd_write(wake, 1), IsOk());
  while (!woken.HasBeenNotified()) ASSERT_THAT(io->RunOnce(), IsOk());
  EXPECT_FALSE(request.result().has_value());
  ASSERT_THAT(bedrock::syscalls::write(in, "x", 1), IsOkAndHolds(1));
  while (!request.result().has_value()) ASSERT_THAT(io->RunOnce(), IsOk());
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(byte, Eq('x'));
}

TEST(MakeLoopIoTest, ARingThatIsTooLargeIsNoRefusal) {
  ASSERT_OK_AND_ASSIGN(FileDescriptor wake, bedrock::syscalls::eventfd(0));
  FakeIo blocking;
  bool has_rings = Ring::Create(kEntries, blocking, wake, [] {}).ok();
  // More than IORING_MAX_ENTRIES.
  constexpr unsigned kTooMany = 1U << 20;
  absl::StatusOr<std::unique_ptr<LoopIo>> io =
      MakeLoopIo(kTooMany, blocking, wake, [] {});
  EXPECT_THAT(bedrock::CarriedErrno(io.status()), Eq(has_rings ? EINVAL : 0));
}

}  // namespace
}  // namespace co
