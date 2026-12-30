// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the stand-ins for glibc's functions (proof_only/glibc_stack_stubs.cc)
// and the proofs of the switch (stack_switch_proof_test.cc) tell each other.
#ifndef RINGWORK_PROOF_GLIBC_STACK_H_
#define RINGWORK_PROOF_GLIBC_STACK_H_

#include <cstddef>

#include "absl/base/nullability.h"

namespace co {

struct GlibcStack {
  // Where a longjmp may go on: on the thread's stack, and on the new one.
  const void *absl_nullable thread_position = nullptr;
  const void *absl_nullable stack_position = nullptr;
  // How many setjmps something came back to.
  int came_back = 0;

  // The mapping of the new stack.
  std::byte *absl_nullable memory = nullptr;
  size_t size = 0;
  bool guarded = false;

  // Whether the program is on the new stack.
  bool on_stack = false;
  // The context that getcontext has filled in, and the one that makecontext
  // has made.
  const void *absl_nullable filled = nullptr;
  const void *absl_nullable made = nullptr;
  // What makecontext was given.
  void *absl_nullable function = nullptr;
  void *absl_nullable argument = nullptr;
  // How many calls have begun, and have run.
  int begun = 0;
  int calls = 0;
  // Whether the first call has gone out to wait, and whether the GoIn that ends
  // its wait has come.
  bool waits = false;
  bool wait_over = false;
};
inline GlibcStack g_glibc_stack;

}  // namespace co

#endif  // RINGWORK_PROOF_GLIBC_STACK_H_
