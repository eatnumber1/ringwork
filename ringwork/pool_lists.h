// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Where the operations of a thread pool are, from Submit to Finish. Nothing
// here locks: the pool makes each call under a lock (ringwork/pool.h), but for
// those on the list that TakeAll gives, which only the Io's thread has. So what
// its threads do is some sequence of these calls.
// ringwork/proof/pool_lists_test.cc proves them.
#ifndef RINGWORK_POOL_LISTS_H_
#define RINGWORK_POOL_LISTS_H_

#include "absl/base/nullability.h"
#include "ringwork/io.h"

namespace co {

// Operations in the order in which they were added. It is made of their
// `in_pool`, so an operation is in one list at most.
class OperationList {
 public:
  bool empty() const { return first_ == nullptr; }
  void Add(Operation &operation);
  // The first, which is then no longer in the list. Null when it is empty.
  Operation *absl_nullable Take();
  // `operation` is in this list.
  void Remove(Operation &operation);

 private:
  Operation *absl_nullable first_ = nullptr;
  Operation *absl_nullable last_ = nullptr;
};

// The operations that no thread has begun.
class WaitingOperations {
 public:
  bool empty() const { return list_.empty(); }
  void Add(Operation &operation);
  // The one that has waited longest, for the caller to carry out, or null.
  Operation *absl_nullable Take();
  // Takes `operation` out if it still waits. False when a thread has it, or
  // had it.
  bool Withdraw(Operation &operation);

 private:
  OperationList list_;
};

// The operations of one Io that have a result and are not finished.
class AnsweredOperations {
 public:
  // True when it is the first since TakeAll: the one to wake the Io's thread
  // for.
  [[nodiscard]] bool Add(Operation &operation, int result);
  OperationList TakeAll();

 private:
  OperationList list_;
};

}  // namespace co

#endif  // RINGWORK_POOL_LISTS_H_
