// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What the stand-ins for preadv2(2) and pread(2)
// (proof_only/file_reads_stubs.cc) keep of the last call to each, and what they
// answer, for the proof of ReadIfInMemory (read_if_in_memory_proof_test.cc).
#ifndef RINGWORK_PROOF_FILE_READS_H_
#define RINGWORK_PROOF_FILE_READS_H_

#include <sys/types.h>

#include <cstddef>

#include "absl/base/nullability.h"

namespace co {

struct FileRead {
  int calls = 0;
  int file = -1;
  const void *absl_nullable data = nullptr;
  size_t size = 0;
  off_t offset = 0;
  int flags = 0;
  // Its answer: an errno, or 0 and a count.
  int error = 0;
  size_t count = 0;
};

struct FileReads {
  FileRead preadv2;
  FileRead pread;
};
// Named proof_, as the state of the stubs is (crux.bzl of bedrock).
inline FileReads g_file_reads __asm__("proof_file_reads");

}  // namespace co

#endif  // RINGWORK_PROOF_FILE_READS_H_
