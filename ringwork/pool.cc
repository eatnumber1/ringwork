// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/pool.h"

#include <sched.h>

#include <cerrno>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/thread.h"
#include "ringwork/io.h"
#include "ringwork/pool_lists.h"

namespace co {
namespace {

// How the threads of a pool began.
class Starts {
 public:
  void Add(const absl::Status &status) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    status_.Update(status);
    ++count_;
    added_.Signal();
  }
  // Waits for `threads` of them. The first error, if there is one.
  absl::Status Wait(size_t threads) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_) {
    absl::MutexLock lock(mutex_);
    while (count_ < threads) added_.Wait(&mutex_);
    return status_;
  }

 private:
  absl::Mutex mutex_;
  absl::CondVar added_;
  size_t count_ ABSL_GUARDED_BY(mutex_) = 0;
  absl::Status status_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace

absl::StatusOr<absl_nonnull std::unique_ptr<ThreadPool>> ThreadPool::Create(
    const Options &options) {
  if (options.threads == 0) {
    return bedrock::InvalidArgumentErrorBuilder()
           << "A thread pool without threads";
  }
  // Outlives the threads, which an error makes the pool end below.
  Starts starts;
  absl_nonnull std::unique_ptr<ThreadPool> pool =
      absl::WrapUnique(new ThreadPool());
  pool->threads_.reserve(options.threads);
  for (size_t i = 0; i < options.threads; ++i) {
    ASSIGN_OR_RETURN(bedrock::Thread thread,
                     bedrock::Thread::Start(
                         {.name = options.name}, [&starts, &started = *pool] {
                           // The umask is of the fs_struct, which threads share
                           // without this.
                           starts.Add(bedrock::syscalls::unshare(CLONE_FS));
                           started.Run();
                         }));
    pool->threads_.push_back(std::move(thread));
  }
  RETURN_IF_ERROR(starts.Wait(options.threads));
  return pool;
}

ThreadPool::~ThreadPool() {
  absl::MutexLock lock(mutex_);
  ending_ = true;
  work_.SignalAll();
}

void ThreadPool::Add(Operation &operation) {
  absl::MutexLock lock(mutex_);
  waiting_.Add(operation);
  work_.Signal();
}

bool ThreadPool::Withdraw(Operation &operation) {
  absl::MutexLock lock(mutex_);
  return waiting_.Withdraw(operation);
}

void ThreadPool::Run() {
  while (Operation *operation = Next()) {
    // Read now: once it is answered the operation may go.
    PoolIo &io = *operation->in_pool.io;
    io.Answer(*operation, operation->Call());
  }
}

Operation *absl_nullable ThreadPool::Next() {
  absl::MutexLock lock(mutex_);
  while (waiting_.empty() && !ending_) work_.Wait(&mutex_);
  return waiting_.Take();
}

PoolIo::PoolIo(ThreadPool &pool, absl::AnyInvocable<void()> wake)
    : pool_(pool), wake_(std::move(wake)) {}

std::optional<int> PoolIo::Submit(Operation &operation) {
  operation.in_pool.io = this;
  bedrock::BlockOnPurpose("a lock that is held only to link an operation",
                          [&] { pool_.Add(operation); });
  return std::nullopt;
}

void PoolIo::Cancel(Operation &operation) {
  bedrock::BlockOnPurpose(
      "locks that are held only to link an operation, and to wake a thread",
      [&] {
        if (pool_.Withdraw(operation)) Answer(operation, -ECANCELED);
      });
}

void PoolIo::Answer(Operation &operation, int result) {
  absl::MutexLock lock(mutex_);
  if (answered_.Add(operation, result)) wake_();
}

OperationList PoolIo::TakeAnswered() {
  absl::MutexLock lock(mutex_);
  return answered_.TakeAll();
}

void PoolIo::FinishAnswered() {
  OperationList answered = TakeAnswered();
  while (Operation *operation = answered.Take()) {
    operation->Finish(operation->in_pool.result);
  }
}

}  // namespace co
