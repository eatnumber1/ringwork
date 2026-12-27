// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Something that happens once, and that coroutines of any thread wait for.
#ifndef RINGWORK_EVENT_H_
#define RINGWORK_EVENT_H_

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/pool_lists.h"

namespace co {

// For what one request does and others need too, such as the first open of a
// file:
//
//   // The one that does it, on success and on failure:
//   registered->Set();
//   // Each of the others:
//   RETURN_IF_ERROR(co_await registered->Wait());
//
// It outlives every Set and Wait of it. A waiter may go on before Set has
// returned, so where neither side can tell which is last, they share it (with a
// std::shared_ptr). Its mutex keeps it from being copied or moved.
class Event {
 public:
  // Has every coroutine that waits go on, each on its own thread, and lets
  // later ones through. It runs none of them. From any thread. Again it does
  // nothing.
  //
  // What was written before it is seen by whoever Wait lets through.
  void Set() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  // Waits for Set. An error means that the request was cancelled first.
  Co<absl::Status> Wait();

 private:
  // Has an operation wait for the event.
  class WaitIo;

  // Has `operation` wait. False when the event is set.
  bool Add(Operation &operation, Inbox &inbox)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  void Cancel(Operation &operation) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  absl::Mutex mutex_;
  bool set_ ABSL_GUARDED_BY(mutex_) = false;
  WaitingOperations waiting_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace co

#endif  // RINGWORK_EVENT_H_
