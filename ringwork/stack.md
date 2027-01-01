# A call that waits in the middle

A coroutine can wait only in its own body. A C library that calls back for its
reads or writes cannot: its functions are between the coroutine and the
callback. `co::Stack` (`ringwork/stack.h`) runs such a call on a stack of its
own, so that the callback can wait:

```cpp
ASSIGN_OR_RETURN(std::unique_ptr<Stack> stack, Stack::Make(kBytes));
...
int got = 0;
auto read = [&] { got = library_read(library); };
CO_RETURN_IF_ERROR(co_await stack->Run(read));

// What the library calls, somewhere inside of library_read:
int ReadCallback(void *file, void *data, int size) {
  absl::StatusOr<size_t> read =
      StackOf(file).Await(co::syscalls::pread, FdOf(file), data, size, 0);
  ...
}
```

`Await` leaves the library where it is and goes back to the coroutine, which
awaits the read on the ring. Then it goes on in the callback, which returns to
the library as if it had blocked.

The coroutine that an `Await` waits for may itself `Run` calls on the same
stack. They run on top of the one that waits, which goes on once they have
ended. A transaction of `ringwork/sqlite.h` waits so for its body.

The switch between the stacks needs more of glibc's `longjmp` than its manual
says. So the first `Stack::Make` of a program tries whether the glibc at hand
does it, and gives an error instead of a stack if not, as does every later one.
A program that makes its stacks as it starts learns of it then.
