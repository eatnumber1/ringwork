// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Which calls of statx_from_memory need the Io, and that each gives what statx
// does.
#include <fcntl.h>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/syscalls.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::bedrock::DirFd;
using ::bedrock::FileDescriptor;
using ::testing::Eq;
using ::testing::Not;

constexpr std::string_view kText = "hello";

class StatxFromMemoryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(path_, bedrock::syscalls::mkdtemp(
                                    ::testing::TempDir() + "/statx.XXXXXX"));
    ASSERT_OK_AND_ASSIGN(dir_, bedrock::syscalls::openat(
                                   DirFd::kCwd, path_, O_RDONLY | O_DIRECTORY));
    ASSERT_OK_AND_ASSIGN(
        file_, bedrock::syscalls::openat(dir_, "file", O_RDWR | O_CREAT,
                                         S_IRUSR | S_IWUSR));
    ASSERT_THAT(bedrock::syscalls::pwrite(file_, kText.data(), kText.size(), 0),
                IsOkAndHolds(Eq(kText.size())));
    ASSERT_THAT(bedrock::syscalls::symlinkat("file", dir_, "symlink"), IsOk());
  }

  // Its size, or what went wrong. Counts in `io_calls_` what reached the Io.
  absl::StatusOr<uint64_t> SizeOf(DirFd dirfd, std::string_view name, int flags,
                                  bool cancelled = false,
                                  unsigned int mask = STATX_SIZE) {
    FakeIo io;
    Request<absl::StatusOr<struct statx>> request(
        io, syscalls::statx_from_memory(dirfd, name, flags, mask));
    if (cancelled) request.Cancel();
    request.Start();
    io_calls_ = io.in_flight();
    if (io_calls_ > 0) io.Finish(0);
    absl::StatusOr<struct statx> found =
        request.result().value_or(absl::InternalError("It has not ended"));
    if (!found.ok()) return found.status();
    return found->stx_size;
  }

  std::string path_;
  FileDescriptor dir_;
  FileDescriptor file_;
  size_t io_calls_ = 0;
};

TEST_F(StatxFromMemoryTest, NeedsNoIoForWhatIsInMemory) {
  EXPECT_THAT(SizeOf(dir_, "file", 0), IsOkAndHolds(Eq(kText.size())));
  EXPECT_THAT(io_calls_, Eq(0u));
  EXPECT_THAT(SizeOf(file_, "", AT_EMPTY_PATH), IsOkAndHolds(Eq(kText.size())));
  EXPECT_THAT(io_calls_, Eq(0u));
  constexpr std::string_view kTarget = "file";
  EXPECT_THAT(SizeOf(dir_, "symlink", AT_SYMLINK_NOFOLLOW),
              IsOkAndHolds(Eq(kTarget.size())));
  EXPECT_THAT(io_calls_, Eq(0u));
}

// No proof tried: it is about what the kernel remembers.
TEST_F(StatxFromMemoryTest, NeedsNoIoForANameThatTheKernelKnowsIsMissing) {
  constexpr std::string_view kName = "none";
  EXPECT_THAT(SizeOf(dir_, kName, 0), Not(IsOk()));
  // ext4 has the kernel remember that, and tmpfs does not.
  int known = bedrock::StatusToErrno(
      bedrock::syscalls::openat2(dir_, kName, O_PATH, RESOLVE_CACHED).status());
  EXPECT_THAT(bedrock::StatusToErrno(SizeOf(dir_, kName, 0).status()),
              Eq(ENOENT));
  EXPECT_THAT(io_calls_, Eq(known == ENOENT ? 0u : 1u));
}

// With the Io or without: it depends on the file system and on the access time.
TEST_F(StatxFromMemoryTest, FollowsASymlink) {
  EXPECT_THAT(SizeOf(dir_, "symlink", 0), IsOkAndHolds(Eq(kText.size())));
}

TEST_F(StatxFromMemoryTest, UsesTheIoOnAnotherMount) {
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor root,
      bedrock::syscalls::openat(DirFd::kCwd, "/", O_RDONLY | O_DIRECTORY));
  EXPECT_THAT(SizeOf(root, "proc", 0), IsOk());
  EXPECT_THAT(io_calls_, Eq(1u));
}

TEST_F(StatxFromMemoryTest, UsesTheIoToAskAServer) {
  EXPECT_THAT(SizeOf(dir_, "file", AT_STATX_FORCE_SYNC),
              IsOkAndHolds(Eq(kText.size())));
  EXPECT_THAT(io_calls_, Eq(1u));
}

TEST_F(StatxFromMemoryTest, UsesTheIoForAFieldThatMayTakeAWait) {
  EXPECT_THAT(SizeOf(dir_, "file", 0, false, STATX_SIZE | STATX_DIOALIGN),
              IsOkAndHolds(Eq(kText.size())));
  EXPECT_THAT(io_calls_, Eq(1u));
}

TEST_F(StatxFromMemoryTest, GivesTheErrnoOfStatx) {
  EXPECT_THAT(bedrock::StatusToErrno(SizeOf(dir_, "none", 0).status()),
              Eq(ENOENT));
  EXPECT_THAT(bedrock::StatusToErrno(SizeOf(dir_, "file", 0, true).status()),
              Eq(ECANCELED));
  EXPECT_THAT(io_calls_, Eq(0u));
}

}  // namespace
}  // namespace co
