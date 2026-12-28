// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_LOOP_IO_H_
#define RINGWORK_LOOP_IO_H_

#include "absl/status/status.h"
#include "ringwork/io.h"

namespace co {

// An Io that one thread waits on: a Ring, or a PollRing where there is no
// io_uring. MakeLoopIo picks one (ringwork/make_loop_io.h).
class LoopIo : public Io {
 public:
  LoopIo() = default;
  LoopIo(const LoopIo &) = delete;
  LoopIo &operator=(const LoopIo &) = delete;
  LoopIo(LoopIo &&) = delete;
  LoopIo &operator=(LoopIo &&) = delete;
  ~LoopIo() override;

  // Waits until something has finished or another thread has woken it, and runs
  // the coroutines that waited for what has finished, and then those that were
  // put off (Turns). It also returns after a signal.
  virtual absl::Status RunOnce() = 0;
};

}  // namespace co

#endif  // RINGWORK_LOOP_IO_H_
