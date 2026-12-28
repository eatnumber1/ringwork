// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Carries operations out on threads of a pool: those that io_uring has no
// operation for, those that need a umask, and several calls in a row.
//
//   ASSIGN_OR_RETURN(std::unique_ptr<bedrock::BlockingPool> pool,
//                    bedrock::BlockingPool::Create("blocking"));
//
//   // On each thread:
//   Inbox inbox([&] { ... make this thread call inbox.FinishAnswered() ... });
//   PoolIo io(*pool, inbox);
//   ... io.turns().RunPutOff() ...  // For requests on `io` itself (turns.h).
#ifndef RINGWORK_POOL_H_
#define RINGWORK_POOL_H_

#include <optional>

#include "bedrock/blocking_pool.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace co {

// The Io of one thread, on which its methods are called. Any number of them
// share a pool, and a program needs only one. A call that depends on the umask
// sets it, since the calls before may have.
//
// The thread sleeps once its coroutines wait, so the pool makes the call on its
// CPU if it can (BlockingPool::SubmitNear). What computes for long goes to the
// pool by itself, with BlockingPool::Submit.
//
// A cancelled operation that no thread has begun finishes with -ECANCELED and
// its call never runs. One that has begun runs to its end.
class PoolIo final : public Io {
 public:
  // `inbox` is of the same thread, and gets the answers. Both outlive this and
  // what is in flight.
  PoolIo(bedrock::BlockingPool &pool, Inbox &inbox)
      : pool_(pool), inbox_(inbox) {}
  // Nothing is in flight by now.
  ~PoolIo() override = default;

  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;
  Inbox &inbox() override { return inbox_; }

 private:
  bedrock::BlockingPool &pool_;
  Inbox &inbox_;
};

}  // namespace co

#endif  // RINGWORK_POOL_H_
