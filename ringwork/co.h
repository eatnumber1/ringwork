// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Coroutines that wait for operations of an Io.
//
//   Co<absl::StatusOr<int>> LengthOf(BorrowedFd fd, std::span<char> buffer) {
//     co_return co_await Blocking([&] { return Read(fd, buffer); });
//   }
//
// A coroutine starts when it is awaited, and that is in the expression that
// calls it: nothing here can be kept in a variable and awaited later. So what
// the expression passes by reference, a temporary too, lives until the
// coroutine has ended.
//
// All coroutines of a request run on one thread, the one that calls
// Request::Start and Operation::Finish.

#ifndef RINGWORK_CO_H_
#define RINGWORK_CO_H_

// include-cleaner attributes EUCLEAN to this header, not <cerrno>.
#include <asm-generic/errno.h>

#include <cerrno>
#include <coroutine>
#include <cstddef>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "ringwork/io.h"
#include "ringwork/turns.h"

namespace co {

namespace internal {
struct PromiseBase;
template <typename T>
struct Promise;
template <typename T>
class TaskAwaiter;
template <typename T>
struct GeneratorPromise;

// Owns a coroutine that has not been awaited yet.
template <typename T>
class Unawaited {
 public:
  using Handle = std::coroutine_handle<Promise<T>>;

  explicit Unawaited(Handle handle) : handle_(handle) {}
  Unawaited(const Unawaited &) = delete;
  Unawaited &operator=(const Unawaited &) = delete;
  ~Unawaited() {
    if (handle_) handle_.destroy();
  }

  Handle Release() { return std::exchange(handle_, nullptr); }

 private:
  Handle handle_;
};
}  // namespace internal

namespace internal {
template <typename T>
class CancellableAwaiter;
}

// Cancels one Cancellable task from outside its coroutines, on their thread:
//
//   CancelSource source;  // FUSE's INTERRUPT finds it by the request's number.
//   const absl::Status served = co_await Cancellable(source, Serve(request));
//
// It outlives the task, and serves only that one.
class CancelSource {
 public:
  CancelSource() = default;
  CancelSource(const CancelSource &) = delete;
  CancelSource &operator=(const CancelSource &) = delete;

  // Before the task it makes the task start cancelled, and after it does
  // nothing.
  void Cancel() {
    cancelled_ = true;
    if (scope_ != nullptr) scope_->Cancel();
  }

 private:
  template <typename T>
  friend class internal::CancellableAwaiter;

  bool cancelled_ = false;
  // The task's, while it runs.
  Scope *absl_nullable scope_ = nullptr;
};

// As only a call in the co_await's own expression fits, the coroutine of a Co
// ends before the one that awaits it. So clang may put its frame into that
// one's, with no memory from the heap.
template <typename T>
class [[clang::coro_await_elidable]] Co;

// What a coroutine that gives a T returns. `co_await F()` gives the T.
// Clang refuses one that is kept longer than a temporary it was passed, or
// that a function which is no coroutine returns.
template <typename T>
class [[nodiscard, clang::coro_return_type, clang::coro_lifetimebound]] Co
    : public internal::Unawaited<T> {
 public:
  using promise_type = internal::Promise<T>;
  using internal::Unawaited<T>::Unawaited;
};

// What Shielded returns.
template <typename T>
class [[nodiscard]] ShieldedCo : public internal::Unawaited<T> {
 public:
  using internal::Unawaited<T>::Unawaited;
};

// What WhenAll returns.
template <typename... T>
class [[nodiscard]] CoGroup {
 public:
  explicit CoGroup(Co<T> &...tasks) : tasks_(tasks.Release()...) {}
  CoGroup(const CoGroup &) = delete;
  CoGroup &operator=(const CoGroup &) = delete;

  std::tuple<internal::Unawaited<T>...> &tasks() { return tasks_; }

 private:
  std::tuple<internal::Unawaited<T>...> tasks_;
};

// `co_await Shielded(F())` runs F to its end though the request is cancelled:
// for a change that has to be recorded once it is made.
template <typename T>
ShieldedCo<T> Shielded(Co<T> task) {
  return ShieldedCo<T>(task.Release());
}

// What Cancellable returns.
template <typename T>
class [[nodiscard]] CancellableCo : public internal::Unawaited<T> {
 public:
  CancellableCo(CancelSource &source, internal::Unawaited<T>::Handle handle)
      : internal::Unawaited<T>(handle), source_(source) {}

  CancelSource &source() const { return source_; }

 private:
  CancelSource &source_;
};

// `co_await Cancellable(source, F())` runs F so that source.Cancel() asks for
// its early end, and leaves the coroutine that awaits it alone. It is cancelled
// with that one too.
template <typename T>
CancellableCo<T> Cancellable(CancelSource &source, Co<T> task) {
  return CancellableCo<T>(source, task.Release());
}

// `auto [a, b] = co_await WhenAll(F(), G())` runs the tasks side by side. When
// one gives an error the others are cancelled. It waits for all of them in any
// case, so none outlives the expression.
template <typename... T>
  requires(sizeof...(T) > 0)
CoGroup<T...> WhenAll(Co<T>... tasks) {
  return CoGroup<T...>(tasks...);
}

// `co_await Blocking(call)` carries `call` out where it may block, and gives
// its value, or the errno that it answered as -errno. In a cancelled scope it
// gives ECANCELED and `call` never runs.
//
// `co_await Blocking(io, call)` has `io` carry it out, and not the request's
// Io: for work that has a thread of its own, such as the one writer of a
// database. `io` is called on this thread, and finishes the operation on it.
class [[nodiscard]] Blocking {
 public:
  explicit Blocking(absl::FunctionRef<int()> call) : call_(call) {}
  Blocking(Io &io, absl::FunctionRef<int()> call) : io_(&io), call_(call) {}
  Blocking(const Blocking &) = delete;
  Blocking &operator=(const Blocking &) = delete;

  Io *absl_nullable io() const { return io_; }
  absl::FunctionRef<int()> call() const { return call_; }

 private:
  Io *absl_nullable io_ = nullptr;
  absl::FunctionRef<int()> call_;
};

// `co_await OnRing(name, prepare, call)` is Blocking(call) for what io_uring
// has an operation for: `prepare` writes the ring's entry (Operation says how),
// and `call` does the same where there is no ring, or none that knows it. An
// error says `name`, a literal.
//
// This is how another library adds operations of its own: whatever io_uring
// has, IORING_OP_URING_CMD of a driver included, needs nothing in ringwork. One
// that only a ring can do lets `call` answer -EOPNOTSUPP. One that answers more
// than once (IORING_CQE_F_MORE) ends at its last answer and gives its first:
// right for IORING_OP_SEND_ZC, while a multishot one ends only when cancelled.
class [[nodiscard]] OnRing {
 public:
  OnRing(std::string_view name, absl::FunctionRef<void(RingEntry &)> prepare,
         absl::FunctionRef<int()> call)
      : name_(name), prepare_(prepare), call_(call) {}
  OnRing(const OnRing &) = delete;
  OnRing &operator=(const OnRing &) = delete;

  std::string_view name() const { return name_; }
  absl::FunctionRef<void(RingEntry &)> prepare() const { return prepare_; }
  absl::FunctionRef<int()> call() const { return call_; }

 private:
  std::string_view name_;
  absl::FunctionRef<void(RingEntry &)> prepare_;
  absl::FunctionRef<int()> call_;
};

// `co_await generator.Next()`.
template <typename T>
class [[nodiscard]] NextValue {
 public:
  using Handle = std::coroutine_handle<internal::GeneratorPromise<T>>;

  explicit NextValue(Handle handle) : handle_(handle) {}
  NextValue(const NextValue &) = delete;
  NextValue &operator=(const NextValue &) = delete;

  Handle handle() const { return handle_; }

 private:
  Handle handle_;
};

// A coroutine that gives one T after another, each when it is asked for:
//
//   Generator<Entry> List(BorrowedFd dir) {
//     ...
//     for (const Entry &entry : entries) co_yield entry;
//     co_return absl::OkStatus();
//   }
//
//   Generator<Entry> entries = List(dir);
//   while (const Entry *entry = co_await entries.Next()) { ... }
//   if (!entries.status().ok()) ...
//
// It may be dropped before its end. It is kept in a variable, so what the call
// passes by reference has to outlive that: the compiler refuses a temporary.
template <typename T>
class [[nodiscard, clang::coro_return_type, clang::coro_lifetimebound]]
Generator {
 public:
  using promise_type = internal::GeneratorPromise<T>;
  using Handle = std::coroutine_handle<promise_type>;

  explicit Generator(Handle handle) : handle_(handle) {}
  Generator(const Generator &) = delete;
  Generator &operator=(const Generator &) = delete;
  ~Generator() { handle_.destroy(); }

  // Gives the next value, which stays until the next call, or null at the end.
  // Not again after the end.
  NextValue<T> Next() { return NextValue<T>(handle_); }

  // What the coroutine returned. OK until its end.
  const absl::Status &status() const { return handle_.promise().status; }

 private:
  Handle handle_;
};

// `co_await IsCancelled()`: whether the scope of this coroutine is cancelled.
struct IsCancelled {};

namespace internal {

// Whether a task's result makes WhenAll cancel the others.
template <typename T>
bool Failed(const T &) {
  return false;
}
inline bool Failed(const absl::Status &status) { return !status.ok(); }
template <typename T>
bool Failed(const absl::StatusOr<T> &value) {
  return !value.ok();
}

// Counts the tasks of a WhenAll that have not ended.
class Join {
 public:
  Join(Scope &parent, size_t tasks)
      : scope_(parent, Scope::Reach::kWithParent), left_(tasks) {}

  Scope &scope() { return scope_; }
  void set_waiter(std::coroutine_handle<> waiter) { waiter_ = waiter; }
  bool all_ended() const { return left_ == 0; }

  // What to run now that a task has ended.
  std::coroutine_handle<> TaskEnded(bool failed) {
    if (failed) scope_.Cancel();
    --left_;
    if (left_ > 0 || !waiter_) return std::noop_coroutine();
    return GoOn(waiter_);
  }
  // What to run once all have ended.
  std::coroutine_handle<> GoOn(std::coroutine_handle<> waiter) {
    return scope_.io().turns().HandOver(waiter, put_off_);
  }

 private:
  Scope scope_;
  size_t left_;
  // Null while the tasks are being started.
  std::coroutine_handle<> waiter_;
  PutOff put_off_;
};

// The errno of an operation's negative `answer`. Before Linux 6.18.61 the
// length of a damaged attribute of XFS, 2^31 or more on disk, is a negative
// number that is no errno, and since then an EUCLEAN (0643549ffeca, "xfs:
// reject out-of-range attribute value lengths in xfs_attr_copy_value", and
// 15ccd92a782a, "xfs: reject remote xattr entries with an out-of-range value
// length").
constexpr int ErrnoOf(int answer) {
  constexpr int kMostErrno = 4095;  // MAX_ERRNO, include/linux/err.h
  return answer < -kMostErrno ? EUCLEAN : -answer;
}

class OperationAwaiter {
 public:
  OperationAwaiter(Io *absl_nullable io, absl::FunctionRef<int()> call,
                   Scope &scope)
      : operation_(call), scope_(scope) {
    if (io != nullptr) operation_.SetIo(*io);
  }
  OperationAwaiter(std::string_view name,
                   absl::FunctionRef<void(RingEntry &)> prepare,
                   absl::FunctionRef<int()> call, Scope &scope)
      : name_(name), operation_(prepare, call), scope_(scope) {}

  // It is a handover also when there is nothing to wait for, so that a loop of
  // such operations ends its turn.
  // A co_await calls it on an object.
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
  bool await_ready() const { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> waiter) {
    submitted_ = !scope_.cancelled();
    in_flight_ = submitted_ && scope_.Submit(operation_, waiter);
    if (in_flight_) return std::noop_coroutine();
    return scope_.io().turns().HandOver(waiter, put_off_);
  }
  absl::StatusOr<int> await_resume() {
    if (!submitted_) {
      return bedrock::ErrnoToStatus(ECANCELED, "The request is cancelled");
    }
    if (in_flight_) scope_.Remove(operation_);
    int result = operation_.result();
    if (result < 0) return bedrock::ErrnoToStatus(ErrnoOf(result), name_);
    return result;
  }

 private:
  std::string_view name_ = "Blocking call";
  Operation operation_;
  Scope &scope_;
  bool submitted_ = false;
  // Until it is resumed.
  bool in_flight_ = false;
  PutOff put_off_;
};

template <typename T>
struct ValueAwaiter {
  T value;
  bool await_ready() const { return true; }
  void await_suspend(std::coroutine_handle<>) const {}
  T await_resume() const { return value; }
};

// `co_await RequestInbox()`: the inbox of the thread that the request is on.
struct RequestInbox {};

template <typename T>
class ShieldedAwaiter;
template <typename T>
class CancellableAwaiter;
template <typename... T>
class GroupAwaiter;
template <typename T>
class NextAwaiter;

struct PromiseBase {
  // Set by whoever starts the coroutine.
  Scope *absl_nullable scope = nullptr;
  // One of these is what goes on when it ends. Neither is, for a request's.
  std::coroutine_handle<> waiter;
  Join *absl_nullable join = nullptr;
  // Where this one is put off before it starts, or goes on after a co_yield.
  PutOff put_off;

  // What to run when the thread goes to `next`.
  std::coroutine_handle<> HandOver(std::coroutine_handle<> next) {
    return scope->io().turns().HandOver(next, put_off);
  }

  // What to run when this one has answered the one that awaits it.
  std::coroutine_handle<> GoBack() const {
    scope->io().turns().Count();
    return waiter;
  }

  std::suspend_always initial_suspend() const noexcept { return {}; }

  // The parameters are taken by value, and none of the types can move: only a
  // call that is made in the co_await's own expression fits.
  template <typename T>
  auto await_transform(Co<T> task) {
    return TaskAwaiter<T>(task.Release(), *scope);
  }
  template <typename T>
  auto await_transform(ShieldedCo<T> task) {
    return ShieldedAwaiter<T>(task.Release(), *scope);
  }
  template <typename T>
  auto await_transform(CancellableCo<T> task) {
    return CancellableAwaiter<T>(task.source(), task.Release(), *scope);
  }
  template <typename... T>
  auto await_transform(CoGroup<T...> group) {
    return GroupAwaiter<T...>(group.tasks(), *scope);
  }
  template <typename T>
  auto await_transform(NextValue<T> next) {
    return NextAwaiter<T>(next.handle(), *scope);
  }
  OperationAwaiter await_transform(Blocking blocking) const {
    return OperationAwaiter(blocking.io(), blocking.call(), *scope);
  }
  OperationAwaiter await_transform(OnRing operation) const {
    return OperationAwaiter(operation.name(), operation.prepare(),
                            operation.call(), *scope);
  }
  ValueAwaiter<bool> await_transform(IsCancelled) const {
    return {.value = scope->cancelled()};
  }
  ValueAwaiter<Inbox &> await_transform(RequestInbox) const {
    return {.value = scope->io().inbox()};
  }
};

template <typename T>
struct Promise : PromiseBase {
  std::optional<T> value;

  // The coroutine that goes on is resumed by a tail call, so a loop that
  // awaits does not deepen the stack.
  struct FinalAwaiter {
    bool await_ready() const noexcept { return false; }
    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<Promise> ended) const noexcept {
      Promise &promise = ended.promise();
      if (promise.join != nullptr) {
        return promise.join->TaskEnded(Failed(*promise.value));
      }
      if (promise.waiter) return promise.GoBack();
      return std::noop_coroutine();
    }
    void await_resume() const noexcept {}
  };

  Co<T> get_return_object() {
    return Co<T>(std::coroutine_handle<Promise>::from_promise(*this));
  }
  FinalAwaiter final_suspend() const noexcept { return {}; }
  // The code is built without exceptions; the language asks for this.
  void unhandled_exception() const noexcept {}
  template <typename U>
  void return_value(U &&result) {
    value.emplace(std::forward<U>(result));
  }
};

template <typename T>
struct GeneratorPromise : PromiseBase {
  // Null before the first value and after the last.
  const T *absl_nullable value = nullptr;
  absl::Status status;

  // Goes back to the one that asked.
  struct Answer {
    bool await_ready() const noexcept { return false; }
    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<GeneratorPromise> self) const noexcept {
      return self.promise().GoBack();
    }
    void await_resume() const noexcept {}
  };

  Generator<T> get_return_object() {
    return Generator<T>(
        std::coroutine_handle<GeneratorPromise>::from_promise(*this));
  }
  // `given` is in the generator's frame, or a temporary of the co_yield, and
  // stays while the generator is suspended there.
  Answer yield_value(const T &given) {
    value = &given;
    return {};
  }
  Answer final_suspend() const noexcept { return {}; }
  void unhandled_exception() const noexcept {}
  void return_value(absl::Status end) {
    value = nullptr;
    status = std::move(end);
  }
};

template <typename T>
class NextAwaiter {
 public:
  NextAwaiter(Generator<T>::Handle handle, Scope &scope) : handle_(handle) {
    // Whoever asks says what cancels it.
    handle_.promise().scope = &scope;
  }

  bool await_ready() const { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> waiter) {
    handle_.promise().waiter = waiter;
    return handle_.promise().HandOver(handle_);
  }
  const T *absl_nullable await_resume() const {
    return handle_.promise().value;
  }

 private:
  Generator<T>::Handle handle_;
};

// Runs a coroutine for one that awaits it, and owns it meanwhile.
template <typename T>
class TaskAwaiter {
 public:
  TaskAwaiter(Unawaited<T>::Handle handle, Scope &scope)
      : task_(handle), handle_(handle) {
    handle_.promise().scope = &scope;
  }

  bool await_ready() const { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> waiter) {
    handle_.promise().waiter = waiter;
    return handle_.promise().HandOver(handle_);
  }
  T await_resume() { return *std::move(handle_.promise().value); }

 private:
  Unawaited<T> task_;
  Unawaited<T>::Handle handle_;
};

template <typename T>
class ShieldedAwaiter {
 public:
  ShieldedAwaiter(Unawaited<T>::Handle handle, Scope &parent)
      : scope_(parent, Scope::Reach::kShielded), task_(handle, scope_) {}

  bool await_ready() const { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> waiter) {
    return task_.await_suspend(waiter);
  }
  T await_resume() { return task_.await_resume(); }

 private:
  Scope scope_;
  TaskAwaiter<T> task_;
};

template <typename T>
class CancellableAwaiter {
 public:
  CancellableAwaiter(CancelSource &source, Unawaited<T>::Handle handle,
                     Scope &parent)
      : source_(source),
        scope_(parent, Scope::Reach::kWithParent),
        task_(handle, scope_) {
    source_.scope_ = &scope_;
    if (source_.cancelled_) scope_.Cancel();
  }
  CancellableAwaiter(const CancellableAwaiter &) = delete;
  CancellableAwaiter &operator=(const CancellableAwaiter &) = delete;
  ~CancellableAwaiter() { source_.scope_ = nullptr; }

  bool await_ready() const { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> waiter) {
    return task_.await_suspend(waiter);
  }
  T await_resume() { return task_.await_resume(); }

 private:
  CancelSource &source_;
  Scope scope_;
  TaskAwaiter<T> task_;
};

template <typename... T>
class GroupAwaiter {
 public:
  GroupAwaiter(std::tuple<Unawaited<T>...> &tasks, Scope &parent)
      : join_(parent, sizeof...(T)),
        handles_(std::apply(
            [](auto &...task) { return std::tuple(task.Release()...); },
            tasks)) {}
  GroupAwaiter(const GroupAwaiter &) = delete;
  GroupAwaiter &operator=(const GroupAwaiter &) = delete;
  ~GroupAwaiter() {
    std::apply([](auto... handle) { (handle.destroy(), ...); }, handles_);
  }

  bool await_ready() const { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> waiter) {
    std::apply([this](auto... handle) { (this->Start(handle), ...); },
               handles_);
    if (join_.all_ended()) return join_.GoOn(waiter);
    join_.set_waiter(waiter);
    return std::noop_coroutine();
  }
  std::tuple<T...> await_resume() {
    return std::apply(
        [](auto... handle) {
          return std::tuple<T...>(*std::move(handle.promise().value)...);
        },
        handles_);
  }

 private:
  template <typename Handle>
  void Start(Handle handle) {
    handle.promise().scope = &join_.scope();
    handle.promise().join = &join_;
    Turns &turns = join_.scope().io().turns();
    turns.Run(turns.HandOver(handle, handle.promise().put_off));
  }

  Join join_;
  std::tuple<typename Unawaited<T>::Handle...> handles_;
};

}  // namespace internal

// Runs a coroutine for code that is not one: the one way in.
template <typename T>
class Request {
 public:
  Request(Io &io, Co<T> task [[clang::lifetimebound]])
      : scope_(io), handle_(task.Release()) {
    handle_.promise().scope = &scope_;
  }
  Request(const Request &) = delete;
  Request &operator=(const Request &) = delete;
  // Not while it is started and has no result: its operations are in flight,
  // and what they write to would go.
  ~Request() { handle_.destroy(); }

  // Gives it its first turn: until it waits, or is put off (Turns). Once.
  void Start() { scope_.io().turns().Run(handle_); }

  // Asks for an early end. It still has to be waited for.
  void Cancel() { scope_.Cancel(); }

  // Empty until the coroutine has ended.
  std::optional<T> &result() { return handle_.promise().value; }

 private:
  Scope scope_;
  internal::Unawaited<T>::Handle handle_;
};

}  // namespace co

#endif  // RINGWORK_CO_H_
