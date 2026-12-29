// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// DurableSync for every answer of the kernel: OK is said only if each write
// before it, and a new file's name, is on the disk.
//
// One sync, from every state that earlier writes and syncs can have left (the
// invariant below), which it leaves true. So any number of them, in any order.
//
// Not covered: other errors than two, as none is told from another; that the
// kernel's OK is true, which hangs on the disk too; and SyncDirectoryOf
// (sqlite_open.h).
#include "ringwork/durable_sync.h"

#include <liburing/io_uring.h>

#include <cerrno>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "bedrock/fd.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace co {

// A friend of DurableSync.
class DurableSyncProof {
 public:
  static void Set(DurableSync &sync, int error) { sync.error_ = error; }
  static bool HasFailed(const DurableSync &sync) { return sync.error_ != 0; }
  static bool OwesTheName(const DurableSync &sync) {
    return sync.directory_too_;
  }
};

namespace {

using ::bedrock::Either;

int AnyError(const void *absl_nonnull name) {
  return Either(name) ? ENOSPC : EIO;
}

// The disk and Linux's cache of one file, and of its name.
class Kernel final : public Io {
 public:
  // What is written and not on the disk: of the file, of its name, and of
  // either what the kernel has given up. The syncs are to be `data_only`.
  Kernel(bool dirty, bool name_dirty, bool lost, bool data_only)
      : dirty_(dirty),
        name_dirty_(name_dirty),
        lost_(lost),
        flags_(data_only ? IORING_FSYNC_DATASYNC : 0) {}
  bool AllSynced() const { return !dirty_ && !name_dirty_ && !lost_; }
  // What is lost a DurableSync knows of, and a name that is not synced too.
  bool IsKnownTo(const DurableSync &sync) const {
    return DurableSyncProof::HasFailed(sync) ||
           (!lost_ && (!name_dirty_ || DurableSyncProof::OwesTheName(sync)));
  }

  std::optional<int> Submit(Operation &operation) override {
    std::optional<RingEntry> entry = operation.Entry();
    // The directory's is a call.
    bool &dirty = entry.has_value() ? dirty_ : name_dirty_;
    EXPECT_TRUE(!entry.has_value() || entry->sqe.opcode == IORING_OP_FSYNC);
    EXPECT_TRUE(!entry.has_value() || entry->sqe.fsync_flags == flags_);
    // Of an earlier write that is lost an OK says nothing.
    bool fails = Either("the sync fails");
    if (!fails) {
      dirty = false;
      return 0;
    }
    // It may have failed before it came to the pages.
    if (Either("still dirty")) return -AnyError("full");
    lost_ = lost_ || dirty;
    dirty = false;
    return -AnyError("full");
  }
  void Cancel(Operation & /*operation*/) override {}
  // Nothing here is answered by another thread.
  Inbox &inbox() override { __builtin_trap(); }

 private:
  bool dirty_;
  bool name_dirty_;
  bool lost_;
  const unsigned flags_;
};

PROVED_TEST(DurableSyncTest, OkMeansThatEachWriteBeforeItIsOnTheDisk) {
  bedrock::FileDescriptor fd;
  bool data_only = Either("data only");
  Kernel kernel(Either("written"), Either("name written"), Either("lost"),
                data_only);
  DurableSync sync(fd, "", Either("name owed"));
  bool failed = Either("an earlier sync failed");
  int earlier = failed ? AnyError("full before") : 0;
  DurableSyncProof::Set(sync, earlier);
  if (!kernel.IsKnownTo(sync)) return;

  Request<absl::Status> request(kernel, sync.Sync(data_only));
  request.Start();

  const std::optional<absl::Status> &result = request.result();
  EXPECT_TRUE(result.has_value());
  if (!result.has_value()) return;
  bool ok = result->ok();
  EXPECT_TRUE(!ok || kernel.AllSynced());
  EXPECT_TRUE(!failed || bedrock::StatusToErrno(*result) == earlier);
  EXPECT_TRUE(kernel.IsKnownTo(sync));
  SOMETIMES(ok);
  SOMETIMES(!ok && !failed);
}

}  // namespace
}  // namespace co
