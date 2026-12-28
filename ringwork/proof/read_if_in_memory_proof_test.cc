// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// ReadIfInMemory, over any answer of preadv2(2) and pread(2) (file_reads.h). It
// asks for all that it was asked for. In a run of ReadInMemory it does not
// wait, and marks the run as missing that page just where the kernel says
// EAGAIN. It makes a read that may wait outside a run, or where the kernel
// cannot say what is in memory (EOPNOTSUPP), and else none.
//
// Assumed: the kernel does as preadv2(2) says of RWF_NOWAIT, which sqlite_test
// looks at with a real file.
#include <linux/fs.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>

#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/proof/file_reads.h"
#include "ringwork/read_in_memory.h"
#include "ringwork/run_in_memory.h"

namespace co {
namespace {

using ::bedrock::Any32;
using ::bedrock::Any64;
using ::bedrock::Either;

struct Asked {
  int file = static_cast<int>(Any32("file"));
  std::byte byte = {};
  size_t size = Any64("size");
  off_t offset = static_cast<off_t>(Any64("offset"));

  absl::StatusOr<size_t> Read() {
    return ReadIfInMemory(file, bedrock::SpanOf(&byte, size), offset);
  }
  bool IsIn(const FileRead &read) const {
    return read.file == file && read.data == &byte && read.size == size &&
           read.offset == offset;
  }
};

// Whether `got` is what `read` answered.
bool Tells(const absl::StatusOr<size_t> &got, const FileRead &read) {
  if (read.error != 0) {
    return !got.ok() && bedrock::StatusToErrno(got.status()) == read.error;
  }
  return got.ok() && *got == read.count;
}

PROOF(ReadIfInMemoryProof, WaitsForNoPageInARun) {
  const FileRead &no_wait = g_file_reads.preadv2;
  const FileRead &may_wait = g_file_reads.pread;
  Asked asked;
  RunInMemory run;
  absl::StatusOr<size_t> got = asked.Read();

  EXPECT_TRUE(no_wait.calls == 1);
  EXPECT_TRUE(asked.IsIn(no_wait));
  EXPECT_TRUE(no_wait.flags == RWF_NOWAIT);
  bool missed = no_wait.error == EAGAIN;
  EXPECT_TRUE(run.missed() == missed);
  if (missed) {
    EXPECT_TRUE(run.page().file == asked.file);
    EXPECT_TRUE(run.page().offset == asked.offset);
    EXPECT_TRUE(run.page().size == asked.size);
  }
  bool cannot_say = no_wait.error == EOPNOTSUPP;
  EXPECT_TRUE(may_wait.calls == (cannot_say ? 1 : 0));
  if (cannot_say) EXPECT_TRUE(asked.IsIn(may_wait));
  EXPECT_TRUE(Tells(got, cannot_say ? may_wait : no_wait));
  SOMETIMES(missed);
  SOMETIMES(cannot_say);
  SOMETIMES(got.ok());
}

PROOF(ReadIfInMemoryProof, WaitsOutsideARun) {
  const FileRead &may_wait = g_file_reads.pread;
  Asked asked;
  // One that has ended is none.
  if (Either("after a run")) RunInMemory ended;
  absl::StatusOr<size_t> got = asked.Read();

  EXPECT_TRUE(g_file_reads.preadv2.calls == 0);
  EXPECT_TRUE(may_wait.calls == 1);
  EXPECT_TRUE(asked.IsIn(may_wait));
  EXPECT_TRUE(Tells(got, may_wait));
  SOMETIMES(got.ok());
  SOMETIMES(!got.ok());
}

}  // namespace
}  // namespace co
