// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// ReadInMemory gives what a run with every page in memory said, or an error:
// crux-llvm proves it for every number of missing pages and every answer to a
// fetch, and gtest runs it. Each fetch is of the last page that the run missed,
// and no run is under way while the coroutine waits.
//
// Not covered: a page of more than four bytes, or at an offset below 0
// or from 2^62 on; the library that calls ReadIfInMemory, which
// sqlite_test runs. read_if_in_memory_proof_test has ReadIfInMemory.
#include "ringwork/read_in_memory.h"

#include <liburing/io_uring.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/run_in_memory.h"

namespace co {
namespace {

using ::bedrock::Any32UpTo;
using ::bedrock::Any64;
using ::bedrock::Either;

// An Io for one operation at a time.
class OneAtATime final : public Io {
 public:
  std::optional<int> Submit(Operation &operation) override {
    EXPECT_TRUE(waiting_ == nullptr);
    waiting_ = &operation;
    return std::nullopt;
  }
  void Cancel(Operation & /*operation*/) override {}
  // Nothing here is answered by another thread.
  Inbox &inbox() override { __builtin_trap(); }

  bool waits() const { return waiting_ != nullptr; }
  Operation &Take() { return *std::exchange(waiting_, nullptr); }

 private:
  Operation *absl_nullable waiting_ = nullptr;
};

constexpr uint32_t kMostErrno = 4095;  // include/linux/err.h:MAX_ERRNO

// The library that ReadInMemory calls.
struct Library {
  // What a run with every page says.
  absl::StatusCode says = absl::StatusCode::kUnknown;
  bool answered = false;
  bool missed = false;    // The last run missed a page.
  MissedPage page;        // The last page that it missed.
  int runs = 0;           // On the coroutine's thread.
  int blocking_runs = 0;  // Elsewhere.

  absl::Status Run() {
    ++runs;
    missed = runs <= missing_;
    if (!missed) return Answer();
    // One before it, of which nothing is to be left.
    RunInMemory::Current()->Miss({.file = 0, .offset = 0, .size = 0});
    // Offset and size tell the runs apart. Any size would be a buffer of any
    // size, which crux cannot make.
    page = {.file = file_,
            .offset = offset_ + runs,
            .size = static_cast<size_t>(runs)};
    RunInMemory::Current()->Miss(page);
    // It may say that all is well.
    if (hides_) return absl::OkStatus();
    return bedrock::InternalErrorBuilder();
  }
  absl::Status RunBlocking() {
    ++blocking_runs;
    EXPECT_TRUE(RunInMemory::Current() == nullptr);
    return Answer();
  }

 private:
  // What it reads from, how many runs miss a page, and whether they hide it.
  int file_ = static_cast<int>(Any32UpTo("file", INT_MAX));
  off_t offset_ = static_cast<off_t>(Any64("offset") >> 2);
  int missing_ =
      static_cast<int>(Any32UpTo("runs that miss a page", kMostCalls));
  bool hides_ = Either("hides the error");

  absl::Status Answer() {
    EXPECT_FALSE(answered);
    answered = true;
    if (Either("succeeds")) {
      says = absl::StatusCode::kOk;
      return absl::OkStatus();
    }
    says = absl::StatusCode::kNotFound;
    return bedrock::NotFoundErrorBuilder();
  }
};

// Whether `fetch` reads `page`.
bool Reads(const Operation &fetch, const MissedPage &page) {
  std::optional<RingEntry> entry = fetch.Entry();
  return entry.has_value() && entry->sqe.opcode == IORING_OP_READ &&
         entry->sqe.fd == page.file &&
         entry->sqe.off == static_cast<uint64_t>(page.offset) &&
         entry->sqe.len == page.size;
}

PROVED_TEST(ReadInMemoryProof, TellsWhatARunWithEveryPageSaid) {
  OneAtATime io;
  Library library;
  auto call = [&] { return library.Run(); };
  auto blocking = [&] { return library.RunBlocking(); };
  Request<absl::Status> request(io, ReadInMemory(call, blocking));
  request.Start();
  int fetches = 0;
  // The fetch that fails, or 0 for none.
  auto failing = static_cast<int>(Any32UpTo("failing fetch", kMostCalls));
  // At the file's end nothing is read.
  auto read = static_cast<int>(Any32UpTo("read", kMostCalls));
  // The errno of the wait that failed, if one did.
  int failure = 0;
  // Each run that misses a page is followed by one fetch.
  while (io.waits() && fetches < kMostCalls) {
    EXPECT_TRUE(RunInMemory::Current() == nullptr);
    EXPECT_TRUE(library.missed);
    EXPECT_TRUE(library.runs == fetches + 1);
    ++fetches;
    Operation &fetch = io.Take();
    EXPECT_TRUE(Reads(fetch, library.page));
    if (fetches == failing) {
      failure = 1 + static_cast<int>(Any32UpTo("errno", kMostErrno - 1));
      fetch.Finish(-failure);
    } else {
      fetch.Finish(std::min(read, static_cast<int>(library.page.size)));
    }
  }
  bool gave_up = library.missed && failure == 0;
  EXPECT_TRUE(io.waits() == gave_up);
  // Else what waits is one more fetch, and not `blocking`.
  EXPECT_TRUE(library.runs <= kMostCalls);
  if (library.runs > kMostCalls) return;
  bool cancelled = false;
  if (io.waits()) {
    EXPECT_TRUE(RunInMemory::Current() == nullptr);
    Operation &last = io.Take();
    cancelled = Either("cancelled before `blocking`");
    if (cancelled) {
      failure = ECANCELED;
      last.Finish(-ECANCELED);
    } else {
      last.Finish(last.Call());
    }
  }

  EXPECT_FALSE(io.waits());
  EXPECT_TRUE(library.blocking_runs == (gave_up && !cancelled ? 1 : 0));
  std::optional<absl::Status> &result = request.result();
  EXPECT_TRUE(result.has_value());
  if (!result.has_value()) return;
  EXPECT_TRUE(library.answered == (failure == 0));
  if (failure == 0) {
    EXPECT_TRUE(result->code() == library.says);
  } else {
    EXPECT_TRUE(bedrock::StatusToErrno(*result) == failure);
  }
  SOMETIMES(failure != 0 && !cancelled);
  SOMETIMES(gave_up && !cancelled);
  SOMETIMES(cancelled);
  SOMETIMES(fetches == 0);
  SOMETIMES(result->ok());
}

}  // namespace
}  // namespace co
