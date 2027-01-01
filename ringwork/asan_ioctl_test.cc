// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// ASan checks the buffer of an ioctl(2) only with handle_ioctl=1, which is off
// by default. A host test takes the option from .bazelrc: this shows that it
// reaches the run. It skips in a build without ASan. It is built in each, as
// --config=rtsan says sanitizer=asan and takes no ASan (.bazelrc).
#include <asm-generic/ioctls.h>
#include <fcntl.h>

#include <memory>

#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/backing_syscalls.h"
#include "bedrock/fd.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::bedrock::BackingIoctl;
using ::bedrock::BackingOpenat;
using ::bedrock::DirFd;
using ::bedrock::FileDescriptor;

#if __has_feature(address_sanitizer)
constexpr bool kAddressSanitizer = true;
#else
constexpr bool kAddressSanitizer = false;
#endif

// FIONREAD of a regular file writes an int in every kernel and file system.
// No proof: none tried, as the claim is of what ASan's runtime and the kernel
// do while the program runs; no prover here models either.
TEST(AsanIoctlTest, ReportsABufferTooSmallForWhatTheKernelWrites) {
  if (!kAddressSanitizer) GTEST_SKIP() << "no AddressSanitizer in this build";
  absl::StatusOr<FileDescriptor> file =
      BackingOpenat(DirFd::kCwd, "/proc/self/exe", O_RDONLY);
  ASSERT_THAT(file, IsOk());
  // gtest's EXPECT_DEATH expands to an unbraced if.
  // NOLINTNEXTLINE(readability-inconsistent-ifelse-braces)
  EXPECT_DEATH(
      {
        auto buffer = std::make_unique<char[]>(sizeof(int) - 1);
        EXPECT_THAT(BackingIoctl(*file, FIONREAD, buffer.get()), IsOk());
      },
      "heap-buffer-overflow");
}

}  // namespace
}  // namespace co
