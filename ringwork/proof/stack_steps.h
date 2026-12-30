// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The two sides of a co::Stack for crux-llvm, which has one stack: a switch
// runs what the other side does until it switches back, and then returns
// (proof_only/stack_switch_stub.cc). So each time that the call goes on, Run's
// call is called again, and does its next step. A gtest run has the real
// switch.
#ifndef RINGWORK_PROOF_STACK_STEPS_H_
#define RINGWORK_PROOF_STACK_STEPS_H_

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "ringwork/stack.h"
#include "ringwork/stack_switch.h"

namespace co {

// The only stack in crux, and null in gtest: there a call runs as a whole.
inline StackSwitch *absl_nullable g_one_stack = nullptr;
// What the coroutine does once the call has gone out, and whether it comes back
// in. Null in a proof whose call ends its step with the wait.
inline absl::FunctionRef<bool()> *absl_nullable g_stack_coroutine = nullptr;
// Where the side that does not run goes on.
inline StackPosition *absl_nullable g_waiting_position = nullptr;

class StackProof {
 public:
  // The call that Run has begun.
  static void CallOf(StackSwitch &stack) { stack.call_(); }
  static void HasBegun(StackSwitch &stack) { stack.begun_ = false; }
  static void Wait(Stack &stack, StackWait &wait) {
    stack.switch_->GoOut(wait);
  }
  // What StackSwitch::Calls does at the end of a call.
  static void End(Stack &stack) { stack.switch_->Leave(nullptr); }
  static StackWait *absl_nullable WaitOf(Stack &stack) {
    return stack.switch_->wait_;
  }
};

}  // namespace co

#endif  // RINGWORK_PROOF_STACK_STEPS_H_
