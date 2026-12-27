// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How an operation that another thread answered gets back to its own.
#ifndef RINGWORK_INBOX_H_
#define RINGWORK_INBOX_H_

#include <utility>

#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/synchronization/mutex.h"
#include "ringwork/io.h"
#include "ringwork/pool_lists.h"

namespace co {

// clang's -Wthread-safety-negative reads `!mutex_` in an annotation through an
// operator! that answers the mutex itself, which absl::Mutex lacks (clang's
// thread safety analysis documentation, "Negative capabilities").
inline const absl::Mutex &operator!(const absl::Mutex &mutex) {
  // The analysis wants the mutex itself back, not a copy.
  // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter)
  return mutex;
}

// The answers for one thread that runs coroutines, from any thread. One is
// enough for all that the thread waits for: its PoolIo and each Event.
// It outlives the operations that answer here. Its mutex keeps it from being
// copied or moved.
class Inbox {
 public:
  // `wake` makes the inbox's thread call FinishAnswered, by an eventfd(2) for
  // example. It is called for each answer that finds no other untaken, on the
  // thread that answers. It must not block, and must not call this inbox or
  // what answers to it.
  explicit Inbox(absl::AnyInvocable<void()> wake) : wake_(std::move(wake)) {}

  // Has `operation` finish with `result` on the inbox's thread. Once this has
  // begun the operation may go.
  void Answer(Operation &operation, int result)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // Finishes every operation that has an answer, and so runs coroutines. An
  // answer that comes meanwhile is left for another call, with a wake of its
  // own. On the inbox's thread, and not from a coroutine.
  void FinishAnswered() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  OperationList TakeAnswered() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  absl::Mutex mutex_;
  AnsweredOperations answered_ ABSL_GUARDED_BY(mutex_);
  // Called under the lock: whoever takes the last answer, and may then destroy
  // this, cannot do so before the call has returned.
  absl::AnyInvocable<void()> wake_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace co

#endif  // RINGWORK_INBOX_H_
