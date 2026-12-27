// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// A pool whose second thread is refused a umask of its own.
#include <atomic>
#include <cerrno>

#include "absl/status/status.h"
#include "bedrock/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/pool.h"

namespace co {
namespace {

using ::testing::Eq;

std::atomic<int> g_calls = 0;

}  // namespace

// bedrock::syscalls::unshare, which the linker sends here.
absl::Status FakeUnshare(int flags) __asm__(
    "__wrap__ZN7bedrock8syscalls7unshareEi");
absl::Status FakeUnshare(int) {
  if (++g_calls != 2) return absl::OkStatus();
  return bedrock::ErrnoToStatus(ENOMEM, "unshare");
}

namespace {

TEST(PoolUnshareTest, APoolWhoseThreadsShareAUmaskIsAnError) {
  EXPECT_THAT(bedrock::StatusToErrno(
                  ThreadPool::Create({.name = "pool", .threads = 3}).status()),
              Eq(ENOMEM));
  EXPECT_THAT(g_calls.load(), Eq(3));
}

}  // namespace
}  // namespace co
