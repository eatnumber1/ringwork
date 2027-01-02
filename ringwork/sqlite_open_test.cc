// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// No proof: none was tried, as it is the kernel that finds a directory.
#include "ringwork/sqlite_open.h"

#include <linux/capability.h>

#include <cerrno>
#include <string>
#include <thread>

#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::Eq;

TEST(SyncDirectoryOfTest, ABareNameIsInTheWorkingDirectory) {
  EXPECT_THAT(SyncDirectoryOf("name"), IsOkAndHolds(0));
}

TEST(SyncDirectoryOfTest, TellsThatTheDirectoryIsGone) {
  std::string gone = absl::StrCat(::testing::TempDir(), "gone/name");
  EXPECT_THAT(bedrock::StatusToErrno(SyncDirectoryOf(gone).status()),
              Eq(ENOENT));
}

// Whoever may not read a directory may have a file in it all the same.
TEST(SyncDirectoryOfTest, IsOkWhereTheCallerMayNotReadTheDirectory) {
  ASSERT_OK_AND_ASSIGN(std::string directory,
                       bedrock::syscalls::mkdtemp(absl::StrCat(
                           ::testing::TempDir(), "unreadable.XXXXXX")));
  ASSERT_THAT(bedrock::syscalls::chmod(directory, 0), IsOk());
  // Root may read each, but for a thread without these.
  std::thread([&directory] {
    ASSERT_OK_AND_ASSIGN(bedrock::syscalls::CapabilitySets sets,
                         bedrock::syscalls::capget());
    sets.effective.Remove(CAP_DAC_OVERRIDE);
    sets.effective.Remove(CAP_DAC_READ_SEARCH);
    ASSERT_THAT(bedrock::syscalls::capset(sets), IsOk());
    EXPECT_THAT(SyncDirectoryOf(absl::StrCat(directory, "/name")),
                IsOkAndHolds(0));
  }).join();
}

}  // namespace
}  // namespace co
