// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_REGISTERED_BUFFER_H_
#define RINGWORK_REGISTERED_BUFFER_H_

#include <cstddef>
#include <cstdint>

namespace co::syscalls {

// Memory that the kernel has put into the table of a Ring (Ring::
// MakeBufferTable), such as the pages of another program. Nobody can read or
// write it but operations of that ring.
struct RegisteredBuffer {
  // All but the first `count` bytes.
  RegisteredBuffer After(size_t count) const {
    return {.place = place, .offset = offset + count, .size = size - count};
  }

  // In the table.
  uint16_t place = 0;
  // Where in the memory this begins.
  size_t offset = 0;
  size_t size = 0;
};

}  // namespace co::syscalls

#endif  // RINGWORK_REGISTERED_BUFFER_H_
