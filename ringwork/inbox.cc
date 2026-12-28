// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/inbox.h"

#include "absl/base/attributes.h"
#include "absl/synchronization/mutex.h"
#include "ringwork/io.h"
#include "ringwork/pool_lists.h"

namespace co {

void Inbox::Answer(Operation &operation, int result) {
  absl::MutexLock lock(mutex_);
  if (answered_.Add(operation, result)) Wake();
}

ABSL_ATTRIBUTE_NOINLINE void Inbox::Wake() { wake_(); }

OperationList Inbox::TakeAnswered() {
  absl::MutexLock lock(mutex_);
  return answered_.TakeAll();
}

void Inbox::FinishAnswered() {
  OperationList answered = TakeAnswered();
  while (Operation *operation = answered.Take()) {
    operation->Finish(operation->in_pool.result);
  }
}

}  // namespace co
