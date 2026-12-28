// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How a read tells ReadInMemory what it missed, through the library that is
// between them (ringwork/read_in_memory.h).
#ifndef RINGWORK_RUN_IN_MEMORY_H_
#define RINGWORK_RUN_IN_MEMORY_H_

#include <sys/types.h>

#include <cstddef>
#include <utility>

#include "absl/base/nullability.h"

namespace co {

struct MissedPage {
  // The library's descriptor, which it keeps.
  int file = -1;
  off_t offset = 0;
  size_t size = 0;
};

// One run of ReadInMemory's `call` on this thread, and what it missed.
class RunInMemory {
 public:
  RunInMemory() : outer_(std::exchange(current_, this)) {}
  RunInMemory(const RunInMemory &) = delete;
  RunInMemory &operator=(const RunInMemory &) = delete;
  RunInMemory(RunInMemory &&) = delete;
  RunInMemory &operator=(RunInMemory &&) = delete;
  ~RunInMemory() { current_ = outer_; }

  // This thread's, or null outside a run.
  static RunInMemory *absl_nullable Current() { return current_; }

  void Miss(MissedPage page) {
    missed_ = true;
    page_ = page;
  }
  bool missed() const { return missed_; }
  // The last that was missed. Not an optional: the compiler reads one before it
  // looks whether it has a value, which crux-llvm refuses.
  const MissedPage &page() const { return page_; }

 private:
  // A thread_local, though no-globals.md of bedrock has none: SQLite gives its
  // pread nothing of the caller's, and each thread has its own run.
  static inline thread_local RunInMemory *absl_nullable current_ = nullptr;

  RunInMemory *absl_nullable outer_;
  bool missed_ = false;
  MissedPage page_;
};

}  // namespace co

#endif  // RINGWORK_RUN_IN_MEMORY_H_
