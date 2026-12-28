// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/pool.h"

#include <cerrno>
#include <optional>

#include "bedrock/blocking.h"
#include "bedrock/blocking_pool.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace co {

std::optional<int> PoolIo::Submit(Operation &operation) {
  bedrock::BlockingPool::Work &work = operation.in_pool.work.emplace(
      // Once it is answered the operation may go.
      [&operation, &inbox = inbox_] {
        inbox.Answer(operation, operation.Call());
      });
  bedrock::BlockOnPurpose("a lock that is held only to link an operation",
                          [&] { pool_.Submit(work); });
  return std::nullopt;
}

void PoolIo::Cancel(Operation &operation) {
  bedrock::BlockOnPurpose(
      "locks that are held only to link an operation, and to wake a thread",
      [&] {
        if (pool_.Withdraw(*operation.in_pool.work)) {
          inbox_.Answer(operation, -ECANCELED);
        }
      });
}

}  // namespace co
