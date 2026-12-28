// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_TURNS_H_
#define RINGWORK_TURNS_H_

#include <coroutine>

#include "absl/base/nullability.h"

namespace co {

// The place of a coroutine that has to wait for its thread. It is part of what
// that coroutine is suspended at, so nothing is allocated.
struct PutOff {
  std::coroutine_handle<> coroutine;
  // The one that was put off after it.
  PutOff *absl_nullable next = nullptr;
};

// Limits how long the coroutines of one Io have the thread before its loop gets
// it back, by how often they hand it on: a loop of co_awaits that never wait
// has no loop in any function. `co_await IsCancelled()` hands nothing on. A
// co_return or co_yield counts but is not put off, so no other request runs
// before what follows its co_await. The turn still ends, as nothing starts any
// more and no coroutine awaits itself.
//
// An Io's loop does not sleep while any_put_off(), but looks for what has
// finished all the same, and calls RunPutOff() once each time round.
class Turns {
 public:
  // chosen: enough for almost all requests to end in one turn, and few enough
  // that a turn of short steps takes some microseconds.
  static constexpr unsigned kHandovers = 128;

  Turns() = default;
  Turns(const Turns &) = delete;
  Turns &operator=(const Turns &) = delete;
  Turns(Turns &&) = delete;
  Turns &operator=(Turns &&) = delete;
  ~Turns() = default;

  // Runs `coroutine` until it, and whatever it hands the thread to, waits or
  // has had its turn. Within another turn it is part of that one.
  void Run(std::coroutine_handle<> coroutine);

  // What to run now that a coroutine hands the thread to `next`: that, or
  // nothing once the turn is over. `next` is then in `place`, which stays until
  // it runs.
  std::coroutine_handle<> HandOver(std::coroutine_handle<> next,
                                   PutOff &place) {
    if (left_ > 0) [[likely]] {
      --left_;
      return next;
    }
    Add(next, place);
    return std::noop_coroutine();
  }

  // Counts a handover that is not put off.
  void Count() {
    if (left_ > 0) --left_;
  }

  bool any_put_off() const { return first_ != nullptr; }

  // Gives a turn to each that is put off now, the oldest first. Those that they
  // put off wait for the next call.
  void RunPutOff();

 private:
  void Add(std::coroutine_handle<> next, PutOff &place);

  unsigned left_ = 0;
  bool running_ = false;
  PutOff *absl_nullable first_ = nullptr;
  PutOff *absl_nullable last_ = nullptr;
};

}  // namespace co

#endif  // RINGWORK_TURNS_H_
