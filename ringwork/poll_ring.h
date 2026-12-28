// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The Io for a thread that may have no io_uring: many systems refuse it to
// containers, or to all but root.
#ifndef RINGWORK_POLL_RING_H_
#define RINGWORK_POLL_RING_H_

#include <cstdint>
#include <optional>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/syscalls.h"
#include "ringwork/held_operations.h"
#include "ringwork/io.h"
#include "ringwork/loop_io.h"

namespace co {

// Used as a Ring is (ringwork/ring.h), by one thread. Each RunOnce looks at all
// that waits here, so this is for tens of operations, and a Ring for thousands.
//
// Polls, and reads and writes of pipes, sockets and character devices, hold no
// thread while they wait, and a cancellation ends them. A pread of what is in
// memory is done here. All else goes to `blocking`, and so does what is ready
// but might wait: a terminal, a pipe before Linux 6.4, a socket before 6.5.
//
// A descriptor stays open until its operation has finished: this looks the
// number up again, where a Ring keeps the file.
class PollRing final : public LoopIo {
 public:
  // `blocking` and `wake` outlive it. RunOnce clears `wake`, an eventfd, when
  // another thread has written to it, and calls `on_wake`.
  PollRing(Io &blocking, const bedrock::FileDescriptor &wake,
           absl::AnyInvocable<void()> on_wake)
      : blocking_(blocking), wake_(wake), on_wake_(std::move(on_wake)) {}
  PollRing(const PollRing &) = delete;
  PollRing &operator=(const PollRing &) = delete;
  PollRing(PollRing &&) = delete;
  PollRing &operator=(PollRing &&) = delete;
  // Nothing is in flight any more.
  ~PollRing() override = default;

  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;
  // That of `blocking`, so `on_wake` has it finish what is answered.
  Inbox &inbox() override { return blocking_.inbox(); }

  absl::Status RunOnce() override;

 private:
  // Has `blocking_` do it. It is a function of its own for
  // //ringwork:bounded_work_test, which can't see that `blocking_` is no
  // PollRing.
  std::optional<int> SubmitElsewhere(Operation &operation);
  // Waits for the descriptors of `held_` and for `wake_`, and answers what is
  // ready. Whether `wake_` is written.
  absl::StatusOr<bool> Wait();
  // Carries out one whose descriptor has `events`. It may have to wait again.
  // False when `blocking_` has it now.
  bool TryNow(HeldOperation &held, int16_t events);

  Io &blocking_;
  const bedrock::FileDescriptor &wake_;
  absl::AnyInvocable<void()> on_wake_;
  HeldOperations held_;
};

}  // namespace co

#endif  // RINGWORK_POLL_RING_H_
