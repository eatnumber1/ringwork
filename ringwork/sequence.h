// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_SEQUENCE_H_
#define RINGWORK_SEQUENCE_H_

#include <cstdint>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "bedrock/steady_map.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace co {

// Has coroutines of one thread go on one after another, by number, for what
// runs side by side and has to be written in order:
//
//   CO_RETURN_IF_ERROR(co_await sequence.Wait(number));
//   ... what only one does at a time ...
//   sequence.Pass();
//
// Whoever gives up its turn without Pass ends them all: those of the later
// turns wait until they are cancelled, as a WhenAll does with them.
class Sequence {
 public:
  Sequence() = default;
  Sequence(const Sequence &) = delete;
  Sequence &operator=(const Sequence &) = delete;
  Sequence(Sequence &&) = delete;
  Sequence &operator=(Sequence &&) = delete;
  // Nobody waits by now.
  ~Sequence() = default;

  // Waits until Pass was called `turn` times. An error means that the request
  // was cancelled first, or, with EINVAL, that another coroutine waits for that
  // turn: each is of one alone.
  Co<absl::Status> Wait(uint64_t turn);

  // Has the coroutine of the next turn go on, once this one waits.
  void Pass();

 private:
  // Has an operation wait for its turn.
  class WaitIo;

  uint64_t turn_ = 0;
  bedrock::SteadyMap<uint64_t, Operation *absl_nullable> waiting_;
};

}  // namespace co

#endif  // RINGWORK_SEQUENCE_H_
