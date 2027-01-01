// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_STACK_WAIT_H_
#define RINGWORK_STACK_WAIT_H_

#include "ringwork/co.h"

namespace co {

// What the coroutine of Stack::Run (stack.h) awaits for the call.
class StackWait {
 public:
  // It has no error to give: the call sees what came of the wait.
  struct Done {};

  StackWait() = default;
  StackWait(const StackWait &) = delete;
  StackWait &operator=(const StackWait &) = delete;
  StackWait(StackWait &&) = delete;
  StackWait &operator=(StackWait &&) = delete;
  virtual ~StackWait();
  virtual Co<Done> Do() = 0;
};

}  // namespace co

#endif  // RINGWORK_STACK_WAIT_H_
