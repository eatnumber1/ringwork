// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// DurableSync for every answer of the kernel, and a cancellation before or
// during its calls: OK is said only if each write before it, and a new file's
// name, is on the disk. Only an fsync that fails is for good.
//
// One sync, from every state that earlier ones can have left (the invariant
// below), which it leaves true. So any number of them, in any order.
//
// Not covered: other errors than two, as none is told from another; that the
// kernel's OK is true; and SyncDirectoryOf (sqlite_open.h).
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
  // Has the sync of the directory not begin.
  void HideDirectory() { directory_opens_ = false; }
  // Has the first call end after a cancellation of `request`.
  void CancelDuringCall(Request<absl::Status> &request) { request_ = &request; }
  // Whether it has said that a sync failed.
  bool has_failed() const { return has_failed_; }
  bool never_began() const { return never_began_; }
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
    if (request_ != nullptr) request_->Cancel();
    if (!entry.has_value() && !directory_opens_) {
      never_began_ = true;
      return -EMFILE;
    }
    // Of an earlier write that is lost an OK says nothing.
    bool fails = Either("the sync fails");
    if (!fails) {
      dirty = false;
      return 0;
    }
    has_failed_ = true;
    // It may have failed before it came to the pages.
    if (!Either("still dirty")) {
      lost_ = lost_ || dirty;
      dirty = false;
    }
    int error = AnyError("full");
    return entry.has_value() ? -error : error;
  }
  void Cancel(Operation & /*operation*/) override {}
  // Nothing here is answered by another thread.
  Inbox &inbox() override { __builtin_trap(); }

 private:
  bool dirty_;
  bool name_dirty_;
  bool lost_;
  const unsigned flags_;
  bool has_failed_ = false;
  bool directory_opens_ = true;
  bool never_began_ = false;
  Request<absl::Status> *absl_nullable request_ = nullptr;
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
  bool cancelled = Either("cancelled before");
  if (cancelled) {
    request.Cancel();
  } else if (!failed && Either("cancelled during it")) {
    kernel.CancelDuringCall(request);
  }
  request.Start();

  const std::optional<absl::Status> &result = request.result();
  EXPECT_TRUE(result.has_value());
  if (!result.has_value()) return;
  bool ok = result->ok();
  EXPECT_TRUE(!ok || kernel.AllSynced());
  EXPECT_TRUE(!failed || bedrock::StatusToErrno(*result) == earlier);
  EXPECT_TRUE(kernel.IsKnownTo(sync));
  EXPECT_TRUE(DurableSyncProof::HasFailed(sync) ==
              (failed || kernel.has_failed()));
  EXPECT_TRUE(!cancelled || failed ||
              bedrock::StatusToErrno(*result) == ECANCELED);
  // One that has begun is told what the kernel says, which is never that.
  EXPECT_TRUE(cancelled || bedrock::StatusToErrno(*result) != ECANCELED);
  SOMETIMES(ok);
  SOMETIMES(!ok && !failed);
}

// The same for a new file whose directory can't be opened now. It is a proof of
// its own, as one more choice in the other makes that take minutes.
PROVED_TEST(DurableSyncTest, ADirectoryThatDoesNotOpenIsNoFailureForGood) {
  bedrock::FileDescriptor fd;
  Kernel kernel(Either("written"), /*name_dirty=*/true, /*lost=*/false,
                /*data_only=*/false);
  kernel.HideDirectory();
  DurableSync sync(fd, "", /*directory_too=*/true);

  Request<absl::Status> request(kernel, sync.Sync(/*data_only=*/false));
  request.Start();

  const std::optional<absl::Status> &result = request.result();
  EXPECT_TRUE(result.has_value());
  if (!result.has_value()) return;
  EXPECT_FALSE(result->ok());
  EXPECT_TRUE(kernel.IsKnownTo(sync));
  EXPECT_TRUE(DurableSyncProof::HasFailed(sync) == kernel.has_failed());
  SOMETIMES(kernel.never_began());
}

}  // namespace
}  // namespace co
