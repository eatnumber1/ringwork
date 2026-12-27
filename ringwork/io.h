// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a coroutine waits for, and who carries it out.
#ifndef RINGWORK_IO_H_
#define RINGWORK_IO_H_

#include <coroutine>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"

namespace ringwork {

class Scope;

// One operation in flight. It lives in the frame of the coroutine that awaits
// it, so it stays where it is until it has finished.
class Operation {
 public:
  // `call` may block. It answers as the kernel does: a value, or -errno.
  explicit Operation(absl::FunctionRef<int()> call) : call_(call) {}
  Operation(const Operation &) = delete;
  Operation &operator=(const Operation &) = delete;

  // Carries it out. For an Io, on a thread that may block.
  int Call() const { return call_(); }

  // Hands `result` to the coroutine that waits, and runs it until it waits
  // again. The operation may be gone when this returns.
  void Finish(int result);

  int result() const { return result_; }

 private:
  friend class Scope;

  absl::FunctionRef<int()> call_;
  int result_ = 0;
  std::coroutine_handle<> waiter_;
  // The other operations of its scope.
  Operation *absl_nullable previous_ = nullptr;
  Operation *absl_nullable next_ = nullptr;
};

// Carries operations out. Every method is called on one thread, and that is
// where it calls Finish.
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

}  // namespace ringwork

#endif  // RINGWORK_IO_H_
