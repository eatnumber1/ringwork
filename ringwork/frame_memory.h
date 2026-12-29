// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_FRAME_MEMORY_H_
#define RINGWORK_FRAME_MEMORY_H_

#include <array>
#include <cstddef>
#include <new>
#include <utility>

#include "absl/base/config.h"
#include "absl/base/nullability.h"

namespace co {

// While it lives, a coroutine that starts on its thread gets the memory of one
// that has ended, and malloc is asked only if there is none:
//
//   FrameMemory memory;  // On the thread's stack, and only one.
//   while (...) RETURN_IF_ERROR(ring->RunOnce());
//
// A request is several coroutines, and the next is the same ones again. It
// keeps as much as they had at most at one time. They may outlive it. Without
// effect in a sanitizer's build, which has to see a use of a coroutine that has
// ended.
class FrameMemory {
 public:
  FrameMemory() { of_thread_ = this; }
  FrameMemory(const FrameMemory &) = delete;
  FrameMemory &operator=(const FrameMemory &) = delete;
  FrameMemory(FrameMemory &&) = delete;
  FrameMemory &operator=(FrameMemory &&) = delete;
  ~FrameMemory();

  // For co.h: the memory of a coroutine that starts on this thread, and what
  // ends it.
  static void *absl_nonnull Take(size_t size) {
    if (!Keeps(size)) return ::operator new(size);
    if (of_thread_ != nullptr) {
      Free *&first = of_thread_->free_[ListOf(size)];
      if (first != nullptr) return std::exchange(first, first->next);
    }
    // Of the list's size though nothing may keep it now: a FrameMemory may
    // begin before the coroutine ends.
    return ::operator new((ListOf(size) + 1) * kStep);
  }
  // `size` is what Take was asked for.
  static void Give(void *absl_nonnull memory, size_t size) {
    if (!Keeps(size) || of_thread_ == nullptr) {
      ::operator delete(memory);
      return;
    }
    Free *&first = of_thread_->free_[ListOf(size)];
    first = new (memory) Free{.next = first};
  }

 private:
  // Memory that no coroutine has.
  struct Free {
    Free *absl_nullable next;
  };

  static bool Keeps(size_t size) { return kKeeps && size <= kMost; }
  static size_t ListOf(size_t size) { return (size - 1) / kStep; }

#if defined(ABSL_HAVE_ADDRESS_SANITIZER) || \
    defined(ABSL_HAVE_MEMORY_SANITIZER) || defined(ABSL_HAVE_THREAD_SANITIZER)
  static constexpr bool kKeeps = false;
#else
  static constexpr bool kKeeps = true;
#endif
  // chosen: a cache line. Coroutines of nearly one size share a list.
  static constexpr size_t kStep = 64;
  // chosen: more than any coroutine of ringwork or fusewire has.
  static constexpr size_t kMost = 4096;

  static inline constinit thread_local FrameMemory *absl_nullable of_thread_ =
      nullptr;

  // The first of each list. All of list n have (n + 1) * kStep bytes.
  std::array<Free *absl_nullable, kMost / kStep> free_ = {};
};

}  // namespace co

#endif  // RINGWORK_FRAME_MEMORY_H_
