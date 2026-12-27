// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Carries operations out on threads of our own: those that io_uring has no
// operation for, those that need a umask, and several calls in a row.
//
//   ASSIGN_OR_RETURN(std::unique_ptr<ThreadPool> pool,
//                    ThreadPool::Create({.name = "blocking", .threads = 16}));
//
//   // On each thread that runs coroutines:
//   Inbox inbox([&] { ... make this thread call inbox.FinishAnswered() ... });
//   PoolIo io(*pool, inbox);
#ifndef RINGWORK_POOL_H_
#define RINGWORK_POOL_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/thread.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/pool_lists.h"

namespace co {

// The threads. Any number of PoolIo share them, each on a thread of its own.
//
// A call can hold its thread for as long as it likes, a dead NFS server's for
// ever, and then the others wait. So give each file system that can hang a pool
// of its own.
class ThreadPool {
 public:
  struct Options {
    // What debuggers call the threads, 15 bytes at most.
    std::string name;
    // How many calls run at once. At least 1.
    size_t threads = 1;
  };

  // The threads have the caller's signal mask. Each has a umask of its own, at
  // first the caller's: a call that depends on it sets it, since the calls
  // before may have.
  static absl::StatusOr<absl_nonnull std::unique_ptr<ThreadPool>> Create(
      const Options &options);
  ThreadPool(const ThreadPool &) = delete;
  ThreadPool &operator=(const ThreadPool &) = delete;
  // Every PoolIo is gone by now.
  ~ThreadPool();

 private:
  friend class PoolIo;

  ThreadPool() = default;

  // For PoolIo.
  void Add(Operation &operation) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  bool Withdraw(Operation &operation) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // What each thread does.
  void Run() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Waits for an operation. Null when the pool ends.
  Operation *absl_nullable Next() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  absl::Mutex mutex_;
  // Signalled for each operation added, and to all at the end.
  absl::CondVar work_;
  WaitingOperations waiting_ ABSL_GUARDED_BY(mutex_);
  bool ending_ ABSL_GUARDED_BY(mutex_) = false;
  // Last: they use the members above until they are joined.
  std::vector<bedrock::Thread> threads_;
};

// The Io of one thread, on which its methods are called.
//
// A cancelled operation that no thread has begun finishes with -ECANCELED and
// its call never runs. One that has begun runs to its end.
class PoolIo final : public Io {
 public:
  // `inbox` is of the same thread, and gets the answers.
  PoolIo(ThreadPool &pool, Inbox &inbox) : pool_(pool), inbox_(inbox) {}
  // Nothing is in flight by now.
  ~PoolIo() override = default;

  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;
  Inbox &inbox() override { return inbox_; }

 private:
  ThreadPool &pool_;
  Inbox &inbox_;
};

}  // namespace co

#endif  // RINGWORK_POOL_H_
