// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Each call twice: on a ring, and as the system call that stands in for it.
// No proof: tried crux-llvm on co::syscalls::fstatvfs, in dcfs's proof of its
// STATFS. It needs a stub for the system call, so it shows how the answer comes
// back, and not what the kernel makes of the arguments, which these check.
#include "ringwork/syscalls.h"

#include <fcntl.h>
#include <linux/fs.h>
#include <linux/quota.h>
#include <linux/stat.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/ioctl_requests.h"  // IWYU pragma: keep
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/ring.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::bedrock::DirFd;
using ::bedrock::FileDescriptor;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::HasSubstr;

namespace sys = ::bedrock::syscalls;

enum class Where { kRing, kCalls };

class SyscallsTest : public ::testing::TestWithParam<Where> {
 protected:
  void SetUp() override {
    absl::StatusOr<std::string> path =
        sys::mkdtemp(::testing::TempDir() + "/syscalls.XXXXXX");
    ASSERT_THAT(path, IsOk());
    path_ = *path;
    absl::StatusOr<FileDescriptor> dir =
        sys::openat(DirFd::kCwd, path_, O_RDONLY | O_DIRECTORY);
    ASSERT_THAT(dir, IsOk());
    dir_ = *std::move(dir);
    absl::StatusOr<FileDescriptor> file =
        sys::openat(dir_, "file", O_RDWR | O_CREAT, 0600);
    ASSERT_THAT(file, IsOk());
    file_ = *std::move(file);
    ASSERT_THAT(sys::pwrite(file_, "hello", 5, 0), IsOkAndHolds(Eq(5u)));
    absl::StatusOr<FileDescriptor> wake = sys::eventfd(0);
    ASSERT_THAT(wake, IsOk());
    wake_ = *std::move(wake);
    absl::StatusOr<std::unique_ptr<Ring>> ring =
        Ring::Create(8, calls_, wake_, [] {});
    ASSERT_THAT(ring, IsOk());
    ring_ = *std::move(ring);
  }

  // What `task` gives. One that may go on the ring has to, where there is one.
  template <typename T>
  T Run(Co<T> task, bool on_ring = true) {
    bool calls = GetParam() == Where::kCalls || !on_ring;
    Io &io = GetParam() == Where::kCalls ? static_cast<Io &>(calls_) : *ring_;
    Request<T> request(io, Co<T>(task.Release()));
    request.Start();
    while (!request.result().has_value()) {
      EXPECT_THAT(calls_.in_flight(), Eq(calls ? 1u : 0u));
      if (calls_.in_flight() > 0) {
        calls_.Finish(0);
      } else if (!ring_->RunOnce().ok()) {
        ADD_FAILURE() << "The ring failed";
        std::abort();
      }
    }
    return *std::move(request.result());
  }

  std::string path_;
  FileDescriptor dir_;
  FileDescriptor file_;
  FakeIo calls_;
  FileDescriptor wake_;
  std::unique_ptr<Ring> ring_;
};

INSTANTIATE_TEST_SUITE_P(Everywhere, SyscallsTest,
                         ::testing::Values(Where::kRing, Where::kCalls),
                         [](const auto &where) {
                           return where.param == Where::kRing ? "Ring"
                                                              : "Calls";
                         });

int ErrnoOf(const absl::Status &status) {
  return bedrock::StatusToErrno(status);
}

TEST_P(SyscallsTest, ReadMovesTheOffsetAndPreadDoesNot) {
  std::array<char, 3> text = {};
  EXPECT_THAT(Run(syscalls::pread(file_, text.data(), 3, 2)),
              IsOkAndHolds(Eq(3u)));
  EXPECT_THAT(std::string_view(text.data(), 3), Eq("llo"));
  EXPECT_THAT(Run(syscalls::read(file_, text.data(), 3)), IsOkAndHolds(Eq(3u)));
  EXPECT_THAT(std::string_view(text.data(), 3), Eq("hel"));
  EXPECT_THAT(Run(syscalls::read(file_, text.data(), 3)), IsOkAndHolds(Eq(2u)));
}

TEST_P(SyscallsTest, PwriteWritesAndTheSyncsSucceed) {
  EXPECT_THAT(Run(syscalls::pwrite(file_, "J", 1, 0)), IsOkAndHolds(Eq(1u)));
  std::array<char, 5> text = {};
  EXPECT_THAT(sys::pread(file_, text.data(), 5, 0), IsOkAndHolds(Eq(5u)));
  EXPECT_THAT(std::string_view(text.data(), 5), Eq("Jello"));
  EXPECT_THAT(Run(syscalls::fsync(file_)), IsOk());
  EXPECT_THAT(Run(syscalls::fdatasync(file_)), IsOk());
}

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, PollGivesTheEventsThatItWasAskedFor) {
  absl::StatusOr<FileDescriptor> counter = sys::eventfd(1);
  ASSERT_THAT(counter, IsOk());
  EXPECT_THAT(Run(syscalls::poll_add(*counter, POLLIN)),
              IsOkAndHolds(Eq(POLLIN)));
  EXPECT_THAT(Run(syscalls::poll_add(*counter, POLLOUT)),
              IsOkAndHolds(Eq(POLLOUT)));
}

TEST_P(SyscallsTest, OpenatGivesADescriptorThatExecCloses) {
  auto opened = Run(syscalls::openat(dir_, "file", O_RDONLY));
  ASSERT_THAT(opened, IsOk());
  EXPECT_THAT(sys::fcntl<F_GETFD>(*opened), IsOkAndHolds(Eq(FD_CLOEXEC)));
  char byte = 0;
  EXPECT_THAT(sys::pread(*opened, &byte, 1, 0), IsOkAndHolds(Eq(1u)));
  EXPECT_THAT(byte, Eq('h'));
}

TEST_P(SyscallsTest, StatxFindsTheSizeByNameAndByDescriptor) {
  auto named = Run(syscalls::statx(dir_, "file", 0, STATX_SIZE));
  ASSERT_THAT(named, IsOk());
  EXPECT_THAT(named->stx_size, Eq(5u));
  auto open = Run(syscalls::statx(file_, "", AT_EMPTY_PATH, STATX_SIZE));
  ASSERT_THAT(open, IsOk());
  EXPECT_THAT(open->stx_size, Eq(5u));
}

TEST_P(SyscallsTest, Getdents64ListsAndNeverUsesTheRing) {
  alignas(8) std::array<char, 1024> entries = {};
  auto listed =
      Run(syscalls::getdents64(dir_, entries.data(), entries.size()), false);
  ASSERT_THAT(listed, IsOkAndHolds(Gt(0)));
  EXPECT_THAT(std::string(entries.data(), static_cast<size_t>(*listed)),
              HasSubstr("file"));
}

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, FstatvfsNeverUsesTheRing) {
  auto told = Run(syscalls::fstatvfs(file_), false);
  ASSERT_THAT(told, IsOk());
  absl::StatusOr<struct statvfs> right = sys::fstatvfs(file_);
  ASSERT_THAT(right, IsOk());
  EXPECT_THAT(told->f_blocks, Eq(right->f_blocks));
  EXPECT_THAT(told->f_namemax, Eq(right->f_namemax));
}

// What the kernel says of quotas depends on the file system of the directory:
// what it says to the blocking call is right.
// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, QuotactlFdNeverUsesTheRing) {
  constexpr int kCommand = QCMD(Q_GETFMT, USRQUOTA);
  std::array<std::byte, sizeof(uint32_t)> told = {};
  std::array<std::byte, sizeof(uint32_t)> right = {};
  absl::Status status =
      Run(syscalls::quotactl_fd(file_, kCommand, 0, told), false);
  EXPECT_THAT(ErrnoOf(status),
              Eq(ErrnoOf(sys::quotactl_fd(file_, kCommand, 0, right))));
  EXPECT_THAT(told, Eq(right));
}

// The kernel may be older than statmount(2) or its options: what it says to the
// blocking call is right.
// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, StatmountMntOptsNeverUsesTheRing) {
  absl::StatusOr<struct statx> root =
      sys::statx(DirFd::kCwd, "/", 0, STATX_MNT_ID_UNIQUE);
  ASSERT_THAT(root, IsOk());
  auto told = Run(syscalls::statmount_mnt_opts(root->stx_mnt_id), false);
  absl::StatusOr<std::string> right = sys::statmount_mnt_opts(root->stx_mnt_id);
  EXPECT_THAT(ErrnoOf(told.status()), Eq(ErrnoOf(right.status())));
  if (right.ok()) {
    EXPECT_THAT(told, IsOkAndHolds(Eq(*right)));
  }
}

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, ReadlinkatNeverUsesTheRing) {
  constexpr std::string_view kTarget = "to";
  ASSERT_THAT(sys::symlinkat(kTarget, dir_, "symlink"), IsOk());
  std::array<char, kTarget.size() + 1> text = {};
  EXPECT_THAT(
      Run(syscalls::readlinkat(dir_, "symlink", text.data(), text.size()),
          false),
      IsOkAndHolds(Eq(kTarget.size())));
  EXPECT_THAT(std::string_view(text.data(), kTarget.size()), Eq(kTarget));
}

// Only a privileged process may open a handle: what the kernel says to the
// blocking call is right.
// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, OpenByHandleAtNeverUsesTheRing) {
  union {
    file_handle handle;
    std::array<std::byte, sizeof(file_handle) + MAX_HANDLE_SZ> room = {};
  };
  handle.handle_bytes = MAX_HANDLE_SZ;
  int mount_id = 0;
  ASSERT_THAT(sys::name_to_handle_at(dir_, "file", handle, mount_id), IsOk());
  auto opened = Run(syscalls::open_by_handle_at(dir_, handle, O_RDONLY), false);
  absl::StatusOr<FileDescriptor> right =
      sys::open_by_handle_at(dir_, handle, O_RDONLY);
  ASSERT_THAT(ErrnoOf(opened.status()), Eq(ErrnoOf(right.status())));
  if (!opened.ok()) GTEST_SKIP() << opened.status();
  char byte = 0;
  EXPECT_THAT(sys::pread(*opened, &byte, 1, 0), IsOkAndHolds(Eq(1u)));
  EXPECT_THAT(byte, Eq('h'));
}

// Not each file system has a version.
// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, IoctlNeverUsesTheRing) {
  uint32_t version = 0;
  uint32_t right_version = 0;
  auto told = Run(syscalls::ioctl<FS_IOC_GETVERSION>(file_, &version), false);
  EXPECT_THAT(
      ErrnoOf(told.status()),
      Eq(ErrnoOf(
          sys::ioctl<FS_IOC_GETVERSION>(file_, &right_version).status())));
  EXPECT_THAT(version, Eq(right_version));
}

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, GetxattrGivesTheLengthAndTheValue) {
  constexpr std::string_view kValue = "blue";
  absl::Status set = sys::fsetxattr(
      file_, "user.color", std::to_array<uint8_t>({'b', 'l', 'u', 'e'}), 0);
  ASSERT_THAT(set, IsOk());
  std::string path = path_ + "/file";
  EXPECT_THAT(Run(syscalls::getxattr(path, "user.color", nullptr, 0)),
              IsOkAndHolds(Eq(kValue.size())));
  std::array<char, kValue.size() + 1> value = {};
  EXPECT_THAT(
      Run(syscalls::getxattr(path, "user.color", value.data(), value.size())),
      IsOkAndHolds(Eq(kValue.size())));
  EXPECT_THAT(std::string_view(value.data(), kValue.size()), Eq(kValue));
  EXPECT_THAT(
      ErrnoOf(Run(syscalls::getxattr(path, "user.color", value.data(), 1))
                  .status()),
      Eq(ERANGE));
}

// NOLINTNEXTLINE(misc-override-with-different-visibility): in the macro.
TEST_P(SyscallsTest, ListxattrNeverUsesTheRing) {
  std::string path = path_ + "/file";
  constexpr size_t kRoom = 1024;
  std::array<char, kRoom> names = {};
  absl::Status set = sys::fsetxattr(file_, "user.color", {}, 0);
  ASSERT_THAT(set, IsOk());
  absl::StatusOr<size_t> right = sys::flistxattr(file_, nullptr, 0);
  ASSERT_THAT(right, IsOk());
  EXPECT_THAT(Run(syscalls::listxattr(path, nullptr, 0), false),
              IsOkAndHolds(Eq(*right)));
  EXPECT_THAT(Run(syscalls::listxattr(path, names.data(), names.size()), false),
              IsOkAndHolds(Eq(*right)));
  EXPECT_THAT(std::string(names.data(), *right), HasSubstr("user.color"));
}

TEST_P(SyscallsTest, NamesAreLinkedRenamedAndRemoved) {
  auto is_there = [&](std::string_view name) {
    return sys::fstatat(dir_, name, AT_SYMLINK_NOFOLLOW).ok();
  };
  EXPECT_THAT(Run(syscalls::linkat(dir_, "file", dir_, "link", 0)), IsOk());
  EXPECT_TRUE(is_there("link"));
  EXPECT_THAT(
      Run(syscalls::renameat2(dir_, "link", dir_, "moved", RENAME_NOREPLACE)),
      IsOk());
  EXPECT_FALSE(is_there("link"));
  EXPECT_TRUE(is_there("moved"));
  EXPECT_THAT(Run(syscalls::unlinkat(dir_, "moved", 0)), IsOk());
  EXPECT_FALSE(is_there("moved"));
  EXPECT_THAT(Run(syscalls::symlinkat("to", dir_, "symlink")), IsOk());
  std::array<char, 8> text = {};
  EXPECT_THAT(sys::readlinkat(dir_, "symlink", text.data(), text.size()),
              IsOkAndHolds(Eq(2u)));
  EXPECT_THAT(std::string_view(text.data(), 2), Eq("to"));
}

TEST_P(SyscallsTest, FlagsReachTheKernel) {
  EXPECT_THAT(
      ErrnoOf(Run(syscalls::renameat2(dir_, "file", dir_, "file2", ~0u))),
      Eq(EINVAL));
  EXPECT_THAT(ErrnoOf(Run(syscalls::unlinkat(dir_, "file", AT_REMOVEDIR))),
              Eq(ENOTDIR));
  EXPECT_THAT(
      ErrnoOf(
          Run(syscalls::openat(dir_, "file", O_RDONLY | O_DIRECTORY)).status()),
      Eq(ENOTDIR));
}

TEST_P(SyscallsTest, EachGivesTheErrno) {
  const FileDescriptor closed;
  char byte = 0;
  EXPECT_THAT(ErrnoOf(Run(syscalls::read(closed, &byte, 1)).status()),
              Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::pread(closed, &byte, 1, 0)).status()),
              Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::pwrite(closed, &byte, 1, 0)).status()),
              Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::fsync(closed))), Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::fdatasync(closed))), Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::poll_add(closed, POLLIN)).status()),
              Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::openat(dir_, "none", 0)).status()),
              Eq(ENOENT));
  EXPECT_THAT(ErrnoOf(Run(syscalls::statx(dir_, "none", 0, 0)).status()),
              Eq(ENOENT));
  EXPECT_THAT(ErrnoOf(Run(syscalls::linkat(dir_, "none", dir_, "x", 0))),
              Eq(ENOENT));
  EXPECT_THAT(ErrnoOf(Run(syscalls::symlinkat("x", dir_, "file"))), Eq(EEXIST));
  EXPECT_THAT(
      ErrnoOf(Run(syscalls::getdents64(file_, &byte, 1), false).status()),
      Eq(ENOTDIR));
  EXPECT_THAT(
      ErrnoOf(Run(syscalls::getxattr(path_ + "/none", "user.color", &byte, 1))
                  .status()),
      Eq(ENOENT));
  EXPECT_THAT(
      ErrnoOf(
          Run(syscalls::listxattr(path_ + "/none", &byte, 1), false).status()),
      Eq(ENOENT));
  EXPECT_THAT(ErrnoOf(Run(syscalls::fstatvfs(closed), false).status()),
              Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::quotactl_fd(
                              closed, QCMD(Q_GETFMT, USRQUOTA), 0, {}),
                          false)),
              Eq(EBADF));
  EXPECT_THAT(ErrnoOf(Run(syscalls::statmount_mnt_opts(0), false).status()),
              Eq(ErrnoOf(sys::statmount_mnt_opts(0).status())));
  EXPECT_THAT(
      ErrnoOf(
          Run(syscalls::readlinkat(dir_, "file", &byte, 1), false).status()),
      Eq(EINVAL));
  EXPECT_THAT(
      ErrnoOf(
          Run(syscalls::open_by_handle_at(dir_, {}, O_RDONLY), false).status()),
      Eq(EINVAL));
  uint32_t version = 0;
  EXPECT_THAT(
      ErrnoOf(Run(syscalls::ioctl<FS_IOC_GETVERSION>(closed, &version), false)
                  .status()),
      Eq(EBADF));
}

TEST_P(SyscallsTest, WhatTheRingWouldTakeOtherwiseIsRefused) {
  char byte = 0;
  EXPECT_THAT(ErrnoOf(Run(syscalls::pread(file_, &byte, 1, -1)).status()),
              Eq(EINVAL));
  EXPECT_THAT(ErrnoOf(Run(syscalls::pwrite(file_, &byte, 1, -1)).status()),
              Eq(EINVAL));
  EXPECT_THAT(ErrnoOf(Run(syscalls::openat(dir_, "new", O_CREAT)).status()),
              Eq(EINVAL));
  EXPECT_THAT(
      ErrnoOf(Run(syscalls::openat(dir_, ".", O_TMPFILE | O_RDWR)).status()),
      Eq(EINVAL));
}

}  // namespace
}  // namespace co
