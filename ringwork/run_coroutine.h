// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_RUN_COROUTINE_H_
#define RINGWORK_RUN_COROUTINE_H_

#include <coroutine>

namespace co {

// Resumes `coroutine`, and returns when it waits or has ended. Every coroutine
// runs in here.
//
// In a build with --config=rtsan the program ends with a report when the
// coroutine makes a library call that may block (RealtimeSanitizer names it),
// or when its thread waited for anything else, a page from a disk included (the
// kernel counts that). bedrock::BlockOnPurpose (bedrock/blocking.h) is exempt.
// The kernel also counts a wait for a page that it is moving, which a machine
// short of memory does (pgmigrate_success in /proc/vmstat).
void RunCoroutine(std::coroutine_handle<> coroutine);

}  // namespace co

#endif  // RINGWORK_RUN_COROUTINE_H_
