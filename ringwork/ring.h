// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The Io that carries operations out on an io_uring.
#ifndef RINGWORK_RING_H_
#define RINGWORK_RING_H_

#include <liburing.h>

#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/syscalls.h"
#include "ringwork/io.h"
#include "ringwork/loop_io.h"
#include "ringwork/pool_lists.h"

namespace co {

// One ring, for the thread that made it: only that thread may use it.
//
// The kernel takes the caller's credentials when RunOnce submits an entry, and
// not when a coroutine awaits it.
class Ring final : public LoopIo {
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

  Ring(const Ring &) = delete;
  Ring &operator=(const Ring &) = delete;
  Ring(Ring &&) = delete;
  Ring &operator=(Ring &&) = delete;
  // Nothing is in flight any more: the kernel may write to an operation's
  // buffers until it has finished.
  ~Ring() override;

  // Keeps the file of `fd` for the commands to its driver
  // (IORING_OP_URING_CMD), so that the kernel need not look `fd` up and count a
  // use of the file for each. Once for a ring, and `fd` stays open for as long
  // as the ring is used. The kernel then lets go of the file only once all that
  // is in flight on the ring has ended, also after a kill.
  absl::Status RegisterFile(const bedrock::FileDescriptor &fd);

  // Makes `places` empty places, for the memory that a driver's commands
  // register (syscalls::RegisteredBuffer). Once for a ring, and at most
  // kMostBuffers.
  absl::Status MakeBufferTable(unsigned places);
  // io_uring/rsrc.c, IORING_MAX_REG_BUFFERS, Linux v7.3.
  static constexpr unsigned kMostBuffers = 1U << 14;

  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;
  // That of `blocking`, so `on_wake` has it finish what is answered.
  Inbox &inbox() override { return inbox_; }

  // Submits all that was started, waits until something has finished or `wake`
  // is written, and runs the coroutines that waited for what has finished, and
  // then those that were put off (Turns). It also returns after a signal.
  absl::Status RunOnce() override;

  // Submits all that was started, and finishes each FunctionOperation that has
  // an answer. It waits for nothing and runs no coroutine, so a coroutine may
  // call it: the rest is the next RunOnce's. A function that gets an answer
  // calls neither this nor RunOnce.
  absl::Status FinishFunctions();

 private:
  // Not the heap's memory: the kernel may write to it after the ring's end, and
  // a mapping that is gone leaves it to the kernel.
  struct Unmap {
    size_t size;
    void operator()(void *absl_nonnull memory) const;
  };
  using Memory = std::unique_ptr<void, Unmap>;

  Ring(absl_nonnull Memory memory, const io_uring &ring, Io &blocking,
       const bedrock::FileDescriptor &wake, absl::AnyInvocable<void()> on_wake)
      : memory_(std::move(memory)),
        ring_(ring),
        blocking_(blocking),
        inbox_(blocking.inbox()),
        wake_(wake),
        on_wake_(std::move(on_wake)) {}

  // The entry for `operation` if this ring can carry it out.
  std::optional<RingEntry> EntryFor(const Operation &operation) const;
  // Has `blocking_` do it. It is a function of its own for
  // //ringwork:bounded_work_test, which can't see that `blocking_` is no Ring.
  std::optional<int> SubmitElsewhere(Operation &operation);
  // Room for one more entry, which has to be written. Null when it is full.
  RingEntry *absl_nullable NextEntry();
  // Gives what waits to the ring while there is room.
  void FillRing();

  // Has the ring do what has come to it, and then looks for completions, or
  // waits for one.
  enum class Then { kLook, kWait };
  absl::Status SubmitAnd(Then then);
  // Once `wake_` is written.
  absl::Status OnWake();
  // Gives an operation the answer that a completion has for it, if any.
  void Answer(const io_uring_cqe &completion);
  // Leaves a completion for the next RunOnce if it would run a coroutine.
  // Whether it did.
  bool Keep(const io_uring_cqe &completion);

  // What `ring_` shares with the kernel.
  absl_nonnull Memory memory_;
  io_uring ring_;
  Io &blocking_;
  Inbox &inbox_;
  const bedrock::FileDescriptor &wake_;
  absl::AnyInvocable<void()> on_wake_;
  absl_nullable std::unique_ptr<io_uring_probe, decltype(&io_uring_free_probe)>
      known_{nullptr, &io_uring_free_probe};
  // The number of RegisterFile's descriptor.
  std::optional<int> registered_;
  // Whether to have the ring poll `wake_` once. It is no read, which could
  // write to this object after its end.
  bool watch_wake_ = true;
  // Those that the ring had no room for, to be started or cancelled, the oldest
  // first. One that finishes leaves it, so that its cancellation cannot meet a
  // later one at the same address.
  WaitingOperations waiting_;
  // What Keep has kept: whether `wake_` is written, and those with an answer.
  bool woken_ = false;
  OperationList kept_;
};

}  // namespace co

#endif  // RINGWORK_RING_H_
