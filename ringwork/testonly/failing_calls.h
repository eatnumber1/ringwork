// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Makes one of the system calls of a program fail. A test that links it needs
// FAILING_CALLS (failing_calls.bzl) in its linkopts.
#ifndef RINGWORK_TESTONLY_FAILING_CALLS_H_
#define RINGWORK_TESTONLY_FAILING_CALLS_H_

#include <cstddef>

namespace co {

// While there is one, the call number `fail_at` of the thread that made it
// fails with `error`, and does nothing.
class FailingCalls {
 public:
  FailingCalls(size_t fail_at, int error);
  FailingCalls(const FailingCalls &) = delete;
  FailingCalls &operator=(const FailingCalls &) = delete;
  FailingCalls(FailingCalls &&) = delete;
  FailingCalls &operator=(FailingCalls &&) = delete;
  ~FailingCalls();

  // Whether the call that comes is the one, and counts it.
  bool Fails();
  int error() const { return error_; }
  bool has_failed_one() const { return count_ > fail_at_; }
  // Counts none of the calls meanwhile.
  template <typename Call>
  auto Paused(const Call &call) {
    paused_ = true;
    auto result = call();
    paused_ = false;
    return result;
  }

 private:
  size_t fail_at_;
  int error_;
  size_t count_ = 0;
  bool paused_ = false;
};

}  // namespace co

#endif  // RINGWORK_TESTONLY_FAILING_CALLS_H_
