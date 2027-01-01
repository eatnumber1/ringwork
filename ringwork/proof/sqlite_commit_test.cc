// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Committed and Synced for every way in which a transaction can end: there is
// one only after a commit, and a Synced only if all that is committed is on the
// disk. PROOFs, as the database is a stand-in (proof_only/
// sqlite_commit_stubs.cc); gtest has the real one in ringwork/sqlite_test.cc,
// whose static_asserts show that nothing else makes one.
//
// Not covered: SQLite, bedrock's Connection and HasLog.
#include "ringwork/sqlite_commit.h"

#include <array>
#include <cerrno>
#include <cstddef>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/sqlite.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/proof/commit_steps.h"

namespace co {

// A friend of both.
class CommitProof {
 public:
  template <typename Token>
  static absl::StatusOr<Token> By(bedrock::sqlite3::Connection &connection,
                                  SqliteBody body) {
    return Token::By(connection, body);
  }
};

namespace {

using ::bedrock::Either;
using ::bedrock::sqlite3::Connection;

// Whether a transaction gives a Token, from any state of the database.
template <typename Token>
bool Gives() {
  g_commit_steps = {.has_log = Either("has a log"),
                    .all_synced = Either("all before is synced"),
                    .is_nested = Either("is in a transaction")};
  g_commit_steps.is_left_over =
      !g_commit_steps.is_nested && Either("has one to roll back");
  // The stand-in looks at nothing of it.
  alignas(Connection) std::array<std::byte, sizeof(Connection)> memory = {};
  // Clang warns of the cast unless it goes through a void *.
  // NOLINTNEXTLINE(bugprone-casting-through-void): so
  auto *place = static_cast<Connection *>(static_cast<void *>(memory.data()));
  Connection &connection = *place;
  auto body = [&](Connection &given) -> absl::Status {
    EXPECT_TRUE(&given == &connection);
    EXPECT_TRUE(g_commit_steps.in_transaction);
    ++g_commit_steps.bodies;
    if (!Either("the body fails")) return absl::OkStatus();
    g_commit_steps.failed = true;
    return bedrock::ErrnoToStatus(ENOENT, "the body");
  };
  return CommitProof::By<Token>(connection, body).ok();
}

PROOF(SqliteCommitProofTest, ACommittedIsOfACommit) {
  bool given = Gives<Committed>();
  EXPECT_TRUE(given == (!g_commit_steps.is_nested && !g_commit_steps.failed));
  EXPECT_TRUE(given == g_commit_steps.committed);
  EXPECT_TRUE(!given || g_commit_steps.bodies == 1);
  EXPECT_TRUE(!g_commit_steps.is_nested || g_commit_steps.bodies == 0);
  SOMETIMES(given);
  SOMETIMES(!given);
}

PROOF(SqliteCommitProofTest, ASyncedIsOfWhatIsOnTheDisk) {
  bool given = Gives<Synced>();
  EXPECT_TRUE(given == (g_commit_steps.has_log && !g_commit_steps.is_nested &&
                        !g_commit_steps.failed));
  EXPECT_TRUE(!given || g_commit_steps.committed);
  EXPECT_TRUE(!given || g_commit_steps.all_synced);
  EXPECT_TRUE(!given || g_commit_steps.bodies == 1);
  // What it can't sync it does not commit, nor even begin.
  EXPECT_TRUE(g_commit_steps.has_log || !g_commit_steps.committed);
  EXPECT_TRUE(g_commit_steps.has_log || g_commit_steps.bodies == 0);
  SOMETIMES(given && g_commit_steps.wrote);
  SOMETIMES(given && !g_commit_steps.wrote);
  SOMETIMES(!given && g_commit_steps.committed);
}

}  // namespace
}  // namespace co
