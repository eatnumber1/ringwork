// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_STACK_H_
#define RINGWORK_STACK_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "ringwork/co.h"
#include "ringwork/stack_switch.h"

namespace co {

// What the coroutine of Stack::Run awaits for the call.
class StackWait {
 public:
  // It has no error to give: the call sees what came of the wait.
  struct Done {};

  StackWait() = default;
  StackWait(const StackWait &) = delete;
  StackWait &operator=(const StackWait &) = delete;
  StackWait(StackWait &&) = delete;
  StackWait &operator=(StackWait &&) = delete;
  virtual ~StackWait();
  virtual Co<Done> Do() = 0;
};

// A stack of its own for a call that waits in the middle, such as one into a C
// library that calls back for its reads (ringwork/stack.md has an example):
//
//   co_await stack.Run([&] { got = library_read(library); });
//
// The library sees a callback that blocks. The thread goes on with other
// coroutines meanwhile, and comes back into the callback on the same thread. So
// the library may hold no mutex then that another coroutine takes, and what it
// changes of the thread the others see too: errno, or how numbers are rounded
// (fesetround(3)).
class Stack {
 public:
  // Of `bytes`, rounded up to whole pages, and 64 KiB below them whose first
  // use ends the program: a deeper call does not write over what is there. A
  // larger frame can step over those: a library that has such is to be built
  // with -fstack-clash-protection.
  static absl::StatusOr<absl_nonnull std::unique_ptr<Stack>> Make(size_t bytes);
  Stack(const Stack &) = delete;
  Stack &operator=(const Stack &) = delete;
  Stack(Stack &&) = delete;
  Stack &operator=(Stack &&) = delete;
  // No Run is under way.
  ~Stack() = default;

  // Runs `call` on this stack, to its end also if the request is cancelled: an
  // Await in it gives what its wait gives then, which is ECANCELED. One Run at
  // a time, but for those that an Await's own coroutine makes: their calls run
  // on top of the one that awaits it, and have ended before that goes on.
  Co<absl::Status> Run(absl::FunctionRef<void()> call);

  // From inside of Run's call alone: has the coroutine of Run await the
  // coroutine `wait(arguments...)`, and gives what that gives.
  template <typename Wait, typename... Arguments>
  auto Await(const Wait &wait, Arguments &&...arguments) {
    Answer<Wait, Arguments...> answer(
        wait, std::forward_as_tuple(std::forward<Arguments>(arguments)...));
    switch_->GoOut(answer);
    return answer.Take();
  }

 private:
  friend class StackProof;  // ringwork/proof/stack_steps.h

  explicit Stack(absl_nonnull std::unique_ptr<StackSwitch> state);

  template <typename T>
  static T ValueOf(const Co<T> &);
  template <typename Wait, typename... Arguments>
  class Answer final : public StackWait {
   public:
    Answer(const Wait &wait, std::tuple<Arguments &&...> arguments)
        : wait_(wait), arguments_(std::move(arguments)) {}
    Co<Done> Do() override {
      co_return co_await Do(std::index_sequence_for<Arguments...>());
    }
    // Once Do has ended.
    auto Take() {
      // Do has set it.
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      return *std::move(value_);
    }

   private:
    // No std::apply, as clang refuses a function that returns a Co and is no
    // coroutine.
    template <size_t... kEach>
    Co<Done> Do(std::index_sequence<kEach...> /*all*/) {
      value_.emplace(co_await wait_(
          std::forward<Arguments>(std::get<kEach>(arguments_))...));
      co_return Done();
    }

    const Wait &wait_;
    std::tuple<Arguments &&...> arguments_;
    std::optional<decltype(ValueOf(
        std::declval<const Wait &>()(std::declval<Arguments>()...)))>
        value_;
  };

  absl_nonnull std::unique_ptr<StackSwitch> switch_;
};

}  // namespace co

#endif  // RINGWORK_STACK_H_
