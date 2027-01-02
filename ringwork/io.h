// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a coroutine waits for, and who carries it out.
#ifndef RINGWORK_IO_H_
#define RINGWORK_IO_H_

#include <liburing/io_uring.h>

#include <array>
#include <coroutine>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/functional/function_ref.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "ringwork/turns.h"

namespace co {

class Inbox;
class Io;
class Scope;

// An entry of a ring that has 128-byte ones (IORING_SETUP_SQE128), as Ring's
// are: FUSE's commands need the room.
struct RingEntry {
  static constexpr size_t kSize = 128;  // linux/io_uring.h, IORING_SETUP_SQE128
  static constexpr size_t kCommandSize = 80;  // linux/io_uring.h, sqe.cmd

  // What the command of an IORING_OP_URING_CMD is written to: `sqe.cmd`, which
  // goes on through `rest`.
  std::span<std::byte, kCommandSize> command() {
    return std::as_writable_bytes(bedrock::SpanOf(this, 1))
        .last<kCommandSize>();
  }

  // The descriptor that the operation is on. After the io_uring_prep_*, which
  // gets -1 in its place.
  void SetFd(bedrock::DirFd fd);
  // The new directory of a link or a rename, in the same way.
  void SetNewDirectory(bedrock::DirFd fd);

  io_uring_sqe sqe;
  std::array<std::byte, sizeof(io_uring_sqe)> rest;
};
static_assert(sizeof(RingEntry) == RingEntry::kSize);
static_assert(offsetof(io_uring_sqe, cmd) ==
              RingEntry::kSize - RingEntry::kCommandSize);

// What a thread pool runs for an operation. It ends in a function of its own
// for
// //ringwork:bounded_work_test, which can't tell what a call holds.
struct PoolWork {
  explicit PoolWork(absl::AnyInvocable<void() &&> call)
      : work(std::move(call)) {}
  PoolWork(const PoolWork &) = delete;
  PoolWork &operator=(const PoolWork &) = delete;
  PoolWork(PoolWork &&) = delete;
  PoolWork &operator=(PoolWork &&) = delete;
  ~PoolWork();

  bedrock::BlockingPool::Work work;
};

// One operation in flight. It lives in the frame of the coroutine that awaits
// it, so it stays where it is until it has finished.
class Operation {
 public:
  // `call` may block. It answers as the kernel does: a value, or -errno.
  explicit Operation(absl::FunctionRef<int()> call) : call_(call) {}
  // The same for one that a ring can carry out: `prepare` writes its entry, all
  // but the user_data, which is the ring's. It writes the same one each time,
  // and may be called more than once.
  Operation(absl::FunctionRef<void(RingEntry &)> prepare,
            absl::FunctionRef<int()> call)
      : prepare_(prepare), call_(call) {}
  Operation(const Operation &) = delete;
  Operation &operator=(const Operation &) = delete;

  // Has `io` carry it out, and not its request's Io. Before it is started.
  void SetIo(Io &io) { io_ = &io; }

  // Carries it out. For an Io, on a thread that may block.
  int Call() const { return call_(); }

  // The entry of a ring for it, if it has one.
  std::optional<RingEntry> Entry() const;

  // One answer of an operation that has more to come, and so still uses its
  // buffers. The first is what the coroutine gets.
  void AnswerEarly(int result);

  // Hands `result`, or an earlier answer, to the coroutine that waits, and
  // gives it a turn (Turns), or to the function of a FunctionOperation. The
  // operation may be gone when this returns.
  void Finish(int result);
  // Whether it is a FunctionOperation.
  bool has_function() const { return has_function_; }

  int result() const { return result_; }

  // What a thread pool, an Event or a Ring keeps of an operation that it has in
  // flight, so that it allocates nothing. Nobody else touches it
  // (ringwork/pool_lists.h).
  struct InPool {
    // The others of the list that it is in.
    Operation *absl_nullable previous = nullptr;
    Operation *absl_nullable next = nullptr;
    // Where its answer goes, if it waits for an event.
    Inbox *absl_nullable inbox = nullptr;
    // Whether it waits for the event, or for room in the ring.
    bool waits = false;
    // Its call, for a thread pool.
    std::optional<PoolWork> work = std::nullopt;
    // What Finish is to be given, once there is an answer.
    int result = 0;
  };
  InPool in_pool;
  // The same for a Ring alone.
  struct InRing {
    // Whether the ring does it, and not its other Io.
    bool taken = false;
    // Whether the ring has its entry.
    bool given = false;
    bool cancelled = false;
    // Whether the ring has its answer, and is still to finish it.
    bool answered = false;
  };
  InRing in_ring;

 private:
  friend class Scope;
  friend class FunctionOperation;

  std::optional<absl::FunctionRef<void(RingEntry &)>> prepare_;
  absl::FunctionRef<int()> call_;
  // Null for its request's.
  Io *absl_nullable io_ = nullptr;
  int result_ = 0;
  bool answered_early_ = false;
  bool has_function_ = false;
  std::coroutine_handle<> waiter_;
  // Those of its request's Io. Set when it is started.
  Turns *absl_nullable turns_ = nullptr;
  // The other operations of its scope.
  Operation *absl_nullable previous_ = nullptr;
  Operation *absl_nullable next_ = nullptr;
};

// An operation that no coroutine waits for: `finished` gets the answer, on the
// thread of the Io, and may end this. The caller gives it to Io::Submit itself,
// once, and what the three refer to outlives it. An answer that Submit returns
// does not go to `finished`.
class FunctionOperation : public Operation {
 public:
  FunctionOperation(absl::FunctionRef<void(RingEntry &)> prepare,
                    absl::FunctionRef<int()> call,
                    absl::FunctionRef<void(int result)> finished)
      : Operation(prepare, call), finished_(finished) {
    has_function_ = true;
  }

 private:
  friend class Operation;

  absl::FunctionRef<void(int result)> finished_;
};

// Carries operations out. Every method is called on one thread, and that is
// where it calls Finish. It may do the work on another thread, and then has a
// way to reach this one, such as the eventfd of a Ring.
class Io {
 public:
  Io() = default;
  Io(const Io &) = delete;
  Io &operator=(const Io &) = delete;
  virtual ~Io();

  // Starts `operation`. An answer means that it has finished already. Without
  // one, Finish is called on it once, after this returns.
  virtual std::optional<int> Submit(Operation &operation) = 0;

  // Asks for an early end of `operation`, which is in flight. It finishes all
  // the same, cancelled or not, and not before this returns.
  virtual void Cancel(Operation &operation) = 0;

  // Where another thread leaves an answer for the coroutines of this one.
  virtual Inbox &inbox() = 0;

  // Of the requests that are on this Io. Its loop has to run what is put off.
  Turns &turns() { return turns_; }

 private:
  Turns turns_;
};

// What one cancellation reaches: a request, or a part of one. It is on the
// coroutines' thread, like everything here.
class Scope {
 public:
  enum class Reach {
    kWithParent,  // Cancelled when the parent is, or was already.
    kShielded,    // The parent's cancellation stops here.
  };

  explicit Scope(Io &io) : io_(io) {}
  Scope(Scope &parent, Reach reach);
  Scope(const Scope &) = delete;
  Scope &operator=(const Scope &) = delete;
  ~Scope();

  // Asks for an early end of all that is in flight here, and of all that is
  // started here later. It runs no coroutine.
  void Cancel();
  bool cancelled() const { return cancelled_; }
  Io &io() const { return io_; }

  // Starts `operation` for `waiter`, which is suspended. False when it has
  // finished already: `waiter` is then not resumed.
  bool Submit(Operation &operation, std::coroutine_handle<> waiter);
  // Takes out an operation of Submit that has finished.
  void Remove(Operation &operation);

 private:
  Io &io_;
  Scope *absl_nullable parent_ = nullptr;
  Reach reach_ = Reach::kWithParent;
  bool cancelled_ = false;
  Operation *absl_nullable operations_ = nullptr;
  Scope *absl_nullable children_ = nullptr;
  // The other children of the parent.
  Scope *absl_nullable previous_ = nullptr;
  Scope *absl_nullable next_ = nullptr;
};

}  // namespace co

#endif  // RINGWORK_IO_H_
