// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SQLITE_WAITS_H_
#define RINGWORK_SQLITE_WAITS_H_

#include <pthread.h>

#include <atomic>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/stack.h"

namespace co {

// How the files of one SQLite connection wait: in the coroutine of a Run while
// SQLite is on its stack, and otherwise by blocking the thread that calls. That
// is so for a connection that is used outside of a Run (its destructor, or
// another connection's sqlite3_backup) and for the threads that a sort has with
// PRAGMA threads.
class SqliteWaits {
 public:
  explicit SqliteWaits(Stack &stack) : stack_(stack) {}
  SqliteWaits(const SqliteWaits &) = delete;
  SqliteWaits &operator=(const SqliteWaits &) = delete;
  SqliteWaits(SqliteWaits &&) = delete;
  SqliteWaits &operator=(SqliteWaits &&) = delete;
  ~SqliteWaits() = default;

  // The first and the last thing that a Run's call does.
  void Begin() { on_stack_.store(pthread_self(), std::memory_order_relaxed); }
  void End() { on_stack_.store(kNoThread, std::memory_order_relaxed); }

  // From here on this Run's call blocks as well, until AwaitAgain(): while
  // SQLite holds a mutex of all connections, which another one on this thread
  // would wait for in vain.
  void BlockFromNow() { End(); }
  void AwaitAgain() { Begin(); }

  // From the Run's call: has its coroutine await the coroutine
  // `body(arguments...)`, whose own Runs are on top of this one, and gives what
  // that gives.
  template <typename Body, typename... Arguments>
  auto StepOut(const Body &body, Arguments &&...arguments) {
    End();
    auto given = stack_.Await(body, std::forward<Arguments>(arguments)...);
    Begin();
    return given;
  }

  // Whether the caller is the Run's call, and may wait.
  bool OnStack() const {
    return on_stack_.load(std::memory_order_relaxed) == pthread_self();
  }

  // Gives what the coroutine `wait(arguments...)` gives.
  template <typename Wait, typename... Arguments>
  auto Do(const Wait &wait, Arguments &&...arguments) {
    if (OnStack() && !HoldsDirectoryMutex()) {
      return stack_.Await(wait, std::forward<Arguments>(arguments)...);
    }
    CallingIo io;
    Request<Result<Wait, Arguments...>> request(
        io, wait(std::forward<Arguments>(arguments)...));
    request.Start();
    while (!request.result().has_value()) io.turns().RunPutOff();
    // The loop's condition.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    return *std::move(request.result());
  }

  // Gives what `call` gives, which may block: not on the thread of the
  // coroutines.
  template <typename Call>
  auto Elsewhere(const Call &call) {
    if constexpr (std::is_void_v<decltype(call())>) {
      MakeElsewhere(call);
    } else {
      Kept<Call> kept(call);
      MakeElsewhere(kept);
      return kept.Take();
    }
  }

  // `code`, once `status` is in SQLite's error log and the answer of
  // SQLITE_FCNTL_LAST_ERRNO.
  int Failed(int code, const absl::Status &status, std::string_view path);
  int last_errno() const { return last_errno_.load(std::memory_order_relaxed); }

 private:
  template <typename T>
  static T ValueOf(const Co<T> &);
  template <typename Wait, typename... Arguments>
  using Result =
      decltype(ValueOf(std::declval<Wait>()(std::declval<Arguments>()...)));

  // Keeps what `call` gives.
  template <typename Call>
  class Kept {
   public:
    explicit Kept(const Call &call) : call_(call) {}
    void operator()() { result_.emplace(call_()); }
    // Once it has been called.
    auto Take() {
      // The call has set it.
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access): as said
      return *std::move(result_);
    }

   private:
    const Call &call_;
    std::optional<decltype(std::declval<const Call &>()())> result_;
  };
  void MakeElsewhere(absl::FunctionRef<void()> call);

  // Whether SQLite may have the mutex of sqlite3_temp_directory: PRAGMA
  // temp_store_directory calls the VFS with it, and another connection on this
  // thread would wait for it in vain. Blocking is right in any case, so it does
  // no harm that another thread may have it.
  static bool HoldsDirectoryMutex();

  // glibc's is an address.
  static constexpr pthread_t kNoThread = 0;

  // Carries each operation out as it is submitted.
  class CallingIo final : public Io {
   public:
    std::optional<int> Submit(Operation &operation) override;
    void Cancel(Operation &operation) override;
    Inbox &inbox() override;

   private:
    std::optional<Inbox> inbox_;
  };

  Stack &stack_;
  std::atomic<pthread_t> on_stack_ = kNoThread;
  std::atomic<int> last_errno_ = 0;
};

}  // namespace co

#endif  // RINGWORK_SQLITE_WAITS_H_
