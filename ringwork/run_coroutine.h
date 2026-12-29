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
// or when its thread waited for anything else (the kernel counts that).
// bedrock::BlockOnPurpose (bedrock/blocking.h) is exempt, and so are the waits
// that page faults may explain, as ringwork gives no realtime guarantees: any
// number in a run that reads a page from a disk, else one for each fault.
void RunCoroutine(std::coroutine_handle<> coroutine);

}  // namespace co

#endif  // RINGWORK_RUN_COROUTINE_H_
