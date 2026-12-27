// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The Io that carries operations out on an io_uring.
#ifndef RINGWORK_RING_H_
#define RINGWORK_RING_H_

#include <liburing.h>

#include <deque>
#include <memory>
#include <optional>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/syscalls.h"
#include "ringwork/io.h"

namespace ringwork {

// One ring, for the thread that made it: only that thread may use it.
//
// The kernel takes the caller's credentials when RunOnce submits an entry, and
// not when a coroutine awaits it.
class Ring : public Io {
 public:
  // Its entries have 128 bytes (RingEntry). It has room for `entries`
  // operations at a time, and more than that wait their turn. `blocking` gets
  // what a ring cannot do, or what this kernel's cannot, and outlives the ring.
  //
  // Another thread reaches this one by writing to `wake`, an eventfd that
  // outlives the ring: RunOnce then clears it and calls `on_wake`.
  static absl::StatusOr<std::unique_ptr<Ring>> Create(
      unsigned entries, Io &blocking, const bedrock::FileDescriptor &wake,
      absl::AnyInvocable<void()> on_wake);

  // Nothing is in flight any more: the kernel may write to an operation's
  // buffers until it has finished.
  ~Ring() override;

  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;

  // Submits all that was started, waits until something has finished or `wake`
  // is written, and runs the coroutines that waited for what has finished. It
  // also returns after a signal.
  absl::Status RunOnce();

 private:
  Ring(Io &blocking, const bedrock::FileDescriptor &wake,
       absl::AnyInvocable<void()> on_wake)
      : blocking_(blocking), wake_(wake), on_wake_(std::move(on_wake)) {}

  // The entry for `operation` if this ring can carry it out.
  std::optional<RingEntry> EntryFor(const Operation &operation) const;
  // Moves entries from `waiting_` to the ring while there is room.
  void FillRing();
  // One poll of `wake_`. It is no read, which could write to this object after
  // its end.
  void WatchWake();

  Io &blocking_;
  const bedrock::FileDescriptor &wake_;
  absl::AnyInvocable<void()> on_wake_;
  std::unique_ptr<io_uring_probe, decltype(&io_uring_free_probe)> known_{
      nullptr, &io_uring_free_probe};
  // Set by Create, before anything else uses it.
  std::optional<io_uring> ring_;
  // In the order they were started. A cancellation is behind its operation, so
  // it cannot meet a later one at the same address.
  std::deque<RingEntry> waiting_;
};

}  // namespace ringwork

#endif  // RINGWORK_RING_H_
