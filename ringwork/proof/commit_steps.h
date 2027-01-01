// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the stand-in for a database (proof_only/sqlite_commit_stubs.cc) and the
// proof of the tokens (sqlite_commit_test.cc) tell each other.
#ifndef RINGWORK_PROOF_COMMIT_STEPS_H_
#define RINGWORK_PROOF_COMMIT_STEPS_H_

namespace co {

struct CommitSteps {
  // Of the database: whether it has a write-ahead log, and whether all that is
  // committed is on the disk.
  bool has_log = false;
  bool all_synced = false;

  // Of the connection: whether it is in a transaction of somebody else's, or in
  // one whose rollback has failed.
  bool is_nested = false;
  bool is_left_over = false;

  // Of the transaction.
  bool in_transaction = false;
  bool committed = false;
  bool wrote = false;
  int bodies = 0;
  // Whether anything has failed.
  bool failed = false;
};
inline CommitSteps g_commit_steps;

}  // namespace co

#endif  // RINGWORK_PROOF_COMMIT_STEPS_H_
