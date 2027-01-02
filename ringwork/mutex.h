// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_MUTEX_H_
#define RINGWORK_MUTEX_H_

#include <deque>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "ringwork/co.h"
#include "ringwork/event.h"

namespace co {

// A lock that a coroutine may hold while it waits. Those that want it get it in
// the order in which they asked, each on its own thread:
//
//   CO_ASSIGN_OR_RETURN(Mutex::Held held, co_await mutex.Lock());
//
// MutexLock, below, is for members that the mutex guards. For what a request
// uses over a wait, such as a connection to a database. What is over before the
// next co_await needs none on one thread, and an absl::Mutex between threads.
class ABSL_LOCKABLE Mutex {
 public:
  // The lock, until it goes.
  class Held {
   public:
    Held(Held &&other) noexcept
        : mutex_(std::exchange(other.mutex_, nullptr)) {}
    Held &operator=(Held &&) = delete;
    Held(const Held &) = delete;
    Held &operator=(const Held &) = delete;
    ~Held() {
      if (mutex_ != nullptr) mutex_->Unlock();
    }

   private:
    friend class Mutex;
    explicit Held(Mutex &mutex) : mutex_(&mutex) {}
    Mutex *absl_nullable mutex_;
  };

  // An error means that the request was cancelled first, perhaps before it
  // asked. So what has to be done in a cancelled one is Shielded.
  Co<absl::StatusOr<Held>> Lock() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

 private:
  // Gives the lock to the next one, or to nobody.
  void Unlock() ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Whether the lock was free, and is now the caller's.
  bool TakeOrQueue(Event &turn) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);
  // Whether the caller, whose turn this is, still waited. If not, it holds the
  // lock. Unlock is done with `turn` after this.
  bool LeaveQueue(const Event &turn) ABSL_EXCLUSIVE_LOCKS_REQUIRED(!mutex_);

  absl::Mutex mutex_;
  bool held_ ABSL_GUARDED_BY(mutex_) = false;
  // In the frames of Lock.
  std::deque<Event *absl_nonnull> waiting_ ABSL_GUARDED_BY(mutex_);
};

// A Mutex::Held that clang's thread safety analysis follows, over a co_await
// too: what is ABSL_GUARDED_BY(mutex) is refused without it.
//
//   MutexLock lock(mutex);
//   CO_RETURN_IF_ERROR(co_await lock.Lock());
//
// The analysis takes the mutex for held from the call of Lock on, whatever Lock
// gives. So await it at once and return on its error, as above.
class ABSL_SCOPED_LOCKABLE MutexLock {
 public:
  explicit MutexLock(Mutex &mutex) ABSL_LOCKS_EXCLUDED(mutex) : mutex_(mutex) {}
  MutexLock(const MutexLock &) = delete;
  MutexLock &operator=(const MutexLock &) = delete;
  MutexLock(MutexLock &&) = delete;
  MutexLock &operator=(MutexLock &&) = delete;
  ~MutexLock() ABSL_UNLOCK_FUNCTION() = default;

  // Once. An error means that the request was cancelled first, and that the
  // mutex is not held.
  Co<absl::Status> Lock() ABSL_EXCLUSIVE_LOCK_FUNCTION();

 private:
  Mutex &mutex_;
  std::optional<Mutex::Held> held_;
};

}  // namespace co

#endif  // RINGWORK_MUTEX_H_
