// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The move of an absl::AnyInvocable that is a lambda with no captures: there is
// nothing to move. At its end Abseil's copies the state onto itself, which crux
// refuses of a memcpy.
#include <cstdint>

#include "absl/base/nullability.h"

// NOLINTNEXTLINE(misc-use-internal-linkage): the linker resolves this name.
void MoveNothing(uint8_t, void *absl_nullable, void *absl_nullable) noexcept
    __asm__(
        "_ZN4absl12lts_2026081722internal_any_invocable19LocalManagerTrivialENS1"
        "_14FunctionToCallEPNS1_15TypeErasedStateES4_");
void MoveNothing(uint8_t /*operation*/, void *absl_nullable /*from*/,
                 void *absl_nullable /*to*/) noexcept {}
