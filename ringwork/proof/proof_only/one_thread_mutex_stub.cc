// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// absl::Mutex where there is one thread: nobody waits, and one that locks it
// twice, or unlocks or destroys it at the wrong time, is found.
#include <cstdint>

#include "bedrock/proof/proved_test.h"

namespace co {
namespace {

// What a Mutex has in its one word, which it begins with as 0.
constexpr intptr_t kFree = 0;
constexpr intptr_t kHeld = 1;

}  // namespace

// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves these names.
void Lock(intptr_t &word) __asm__("_ZN4absl12lts_202608175Mutex4lockEv");
void Lock(intptr_t &word) {
  bedrock::Check(word == kFree, "locked by its holder");
  word = kHeld;
}

void Unlock(intptr_t &word) __asm__("_ZN4absl12lts_202608175Mutex6unlockEv");
void Unlock(intptr_t &word) {
  bedrock::Check(word == kHeld, "unlocked by another");
  word = kFree;
}

void Destroy(const intptr_t &word) __asm__(
    "_ZN4absl12lts_202608175Mutex4DtorEv");
void Destroy(const intptr_t &word) {
  bedrock::Check(word == kFree, "destroyed while it is held");
}
// NOLINTEND(misc-use-internal-linkage)

}  // namespace co
