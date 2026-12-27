// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/pool_lists.h"

#include <utility>

#include "absl/base/nullability.h"
#include "ringwork/io.h"

namespace co {

void OperationList::Add(Operation &operation) {
  operation.in_pool.previous = last_;
  operation.in_pool.next = nullptr;
  if (last_ != nullptr) {
    last_->in_pool.next = &operation;
  } else {
    first_ = &operation;
  }
  last_ = &operation;
}

Operation *absl_nullable OperationList::Take() {
  Operation *first = first_;
  if (first != nullptr) Remove(*first);
  return first;
}

void OperationList::Remove(Operation &operation) {
  Operation *previous = operation.in_pool.previous;
  Operation *next = operation.in_pool.next;
  if (previous != nullptr) {
    previous->in_pool.next = next;
  } else {
    first_ = next;
  }
  if (next != nullptr) {
    next->in_pool.previous = previous;
  } else {
    last_ = previous;
  }
}

void WaitingOperations::Add(Operation &operation) {
  operation.in_pool.waits = true;
  list_.Add(operation);
}

Operation *absl_nullable WaitingOperations::Take() {
  Operation *operation = list_.Take();
  if (operation != nullptr) operation->in_pool.waits = false;
  return operation;
}

bool WaitingOperations::Withdraw(Operation &operation) {
  if (!operation.in_pool.waits) return false;
  operation.in_pool.waits = false;
  list_.Remove(operation);
  return true;
}

bool AnsweredOperations::Add(Operation &operation, int result) {
  const bool is_first = list_.empty();
  operation.in_pool.result = result;
  list_.Add(operation);
  return is_first;
}

OperationList AnsweredOperations::TakeAll() {
  return std::exchange(list_, OperationList());
}

}  // namespace co
