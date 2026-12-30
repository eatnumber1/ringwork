// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The stack of a co::Stack (stack.h), and the switches to it and back.
#ifndef RINGWORK_STACK_SWITCH_H_
#define RINGWORK_STACK_SWITCH_H_

#include <csetjmp>
#include <cstddef>
#include <memory>
#include <span>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/statusor.h"

namespace co {

// What a call waits for (stack.h). Nothing here looks into it.
class StackWait;

// Where a stack is to go on.
struct StackPosition {
  std::jmp_buf registers = {};
#if __has_feature(thread_sanitizer)
  void *absl_nullable fiber = nullptr;
#endif
};

// Goes on at `to`, and returns once something goes on at `from`.
void SwitchStacks(StackPosition &from, StackPosition &to);

// A stack, and a call at a time that runs on it.
class StackSwitch {
 public:
  // As Stack::Make.
  static absl::StatusOr<absl_nonnull std::unique_ptr<StackSwitch>> Make(
      size_t bytes);
  StackSwitch(const StackSwitch &) = delete;
  StackSwitch &operator=(const StackSwitch &) = delete;
  StackSwitch(StackSwitch &&) = delete;
  StackSwitch &operator=(StackSwitch &&) = delete;
  ~StackSwitch();

  // The next GoIn begins `call`, which lives until it has ended. One that is
  // under way waits, and goes on after `call` has ended.
  void Begin(absl::FunctionRef<void()> call) {
    call_ = call;
    begun_ = true;
  }

  // Has the call run until it waits, and gives what it waits for: null once it
  // has ended.
  StackWait *absl_nullable GoIn();

  // From the call: waits, until the next GoIn with no Begin before it. Those
  // with one run their calls on top of this one.
  void GoOut(StackWait &wait);

 private:
  friend class StackProof;  // ringwork/proof/stack_steps.h

  // `memory` is from mmap, and the first `guard` bytes are no part of the
  // stack.
  StackSwitch(std::span<std::byte> memory, size_t guard);

  std::byte *absl_nonnull bottom() { return usable().data(); }
  size_t size() { return usable().size(); }
  std::span<std::byte> usable() { return memory_.subspan(guard_); }

  // Has the stack run Calls, up to its first GoIn.
  void Start();
  [[noreturn]] void Enter();
  // All of the stack's calls, one after another.
  [[noreturn]] static void Calls(StackSwitch *absl_nonnull self);
  // Back to GoIn, which gives `wait`.
  void Leave(StackWait *absl_nullable wait);
  // The calls begun while another waits. Apart from GoOut, whose frame would
  // otherwise save and put back a register that a switch had lost, and so hide
  // that from CheckStackSwitch.
  void RunOnTop();
  static void Nothing() {}

  const std::span<std::byte> memory_;
  const size_t guard_;
  // The one that runs: Begin's.
  absl::FunctionRef<void()> call_ = Nothing;
  // Whether the next GoIn is to begin it.
  bool begun_ = false;
  StackWait *absl_nullable wait_ = nullptr;
  StackPosition inside_;
  StackPosition outside_;
#if __has_feature(address_sanitizer)
  const void *absl_nullable thread_bottom_ = nullptr;
  size_t thread_size_ = 0;
#endif
};

}  // namespace co

#endif  // RINGWORK_STACK_SWITCH_H_
