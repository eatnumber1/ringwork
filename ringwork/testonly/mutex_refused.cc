// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What clang refuses of a co::Mutex and what it guards. The compilation is the
// test: with -verify it fails unless clang gives just the warnings expected
// here. No proof can say this, as it is about the compiler.
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "ringwork/co.h"
#include "ringwork/mutex.h"
#include "ringwork/status_macros.h"

// As errors they would leave no object file for Bazel.
#pragma clang diagnostic warning "-Wthread-safety"

// Nobody calls the examples.
#pragma clang diagnostic ignored "-Wunused-member-function"

namespace co {
namespace {

Co<absl::Status> Wait() {
  co_return (co_await Blocking([] { return 0; })).status();
}

class Counter {
 public:
  Co<absl::Status> Right() {
    MutexLock lock(mutex_);
    CO_RETURN_IF_ERROR(co_await lock.Lock());
    ++count_;
    CO_RETURN_IF_ERROR(co_await Wait());
    ++count_;
    co_return co_await AddOne();
  }

  Co<absl::Status> WithoutTheLock() {
    ++count_;  // expected-warning {{requires holding mutex 'mutex_'}}
    co_return co_await Wait();
  }

  Co<absl::Status> BeforeLock() {
    MutexLock lock(mutex_);
    ++count_;  // expected-warning {{requires holding mutex 'mutex_'}}
    co_return co_await lock.Lock();
  }

  Co<absl::Status> AfterItsScope() {
    {
      MutexLock lock(mutex_);
      CO_RETURN_IF_ERROR(co_await lock.Lock());
      CO_RETURN_IF_ERROR(co_await Wait());
    }
    ++count_;  // expected-warning {{requires holding mutex 'mutex_'}}
    co_return absl::OkStatus();
  }

  Co<absl::Status> CallsWithoutTheLock() {
    co_return co_await AddOne();  // expected-warning {{function 'AddOne'}}
  }

  Co<absl::Status> OfAnotherMutex() {
    MutexLock lock(other_);
    CO_RETURN_IF_ERROR(co_await lock.Lock());
    ++count_;  // expected-warning {{requires holding mutex 'mutex_'}}
    co_return absl::OkStatus();
  }

  // It would wait for itself.
  Co<absl::Status> Twice() {
    MutexLock lock(mutex_);
    CO_RETURN_IF_ERROR(co_await lock.Lock());
    MutexLock again(mutex_);          // expected-warning {{'mutex_' is held}}
    co_return co_await again.Lock();  // expected-warning {{already held}}
  }

 private:
  Co<absl::Status> AddOne() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
    CO_RETURN_IF_ERROR(co_await Wait());
    ++count_;
    co_return absl::OkStatus();
  }

  Mutex mutex_;
  Mutex other_;
  int count_ ABSL_GUARDED_BY(mutex_) = 0;
};

}  // namespace
}  // namespace co
