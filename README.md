# ringwork

A C++ coroutine library for programs that wait for the kernel. Code reads as if
each call blocked, and a thread serves many such pieces of code at once. The
operations go over io_uring.

```cpp
Co<absl::StatusOr<int>> Total(BorrowedFd dir) {
  int total = 0;
  Generator<Entry> entries = List(dir);
  while (const Entry *entry = co_await entries.Next()) ++total;
  if (!entries.status().ok()) co_return entries.status();
  co_return total;
}
```

Everything is in the namespace `co`.

| In `ringwork/co.h` | What it is |
| --- | --- |
| `Co<T>` | What a coroutine returns. It is awaited in the expression that calls it, so what is passed to it by reference is still there |
| `Generator<T>` | A coroutine that gives one value after another, each when it is asked for |
| `WhenAll` | Runs tasks side by side. An error of one cancels the others, and it waits for all |
| `Shielded` | Runs a task to its end though the request is cancelled |
| `IsCancelled` | Whether the request is cancelled. An operation of a cancelled request gives `ECANCELED` without being asked |
| `Blocking` | Waits for a call that may block, on the request's `Io` or on one that it names |
| `OnRing` | Waits for any operation of io_uring. Another library adds its own with it, such as FUSE's commands |
| `Request<T>` | Runs a coroutine for code that is not one |

`ringwork/syscalls.h` has the system calls, with the names and arguments they
have: `co_await co::syscalls::pread(fd, buffer, size, offset)`.

`ringwork/status_macros.h` has `CO_RETURN_IF_ERROR` and `CO_ASSIGN_OR_RETURN`,
because Abseil's macros say `return`, which a coroutine cannot.

`ringwork/ring.h` has `Ring`, the io_uring of one thread. What a ring or the
running kernel cannot do goes to another `Io`.

`ringwork/turns.h` has `Turns`, which limits how long a coroutine has the
thread. One that goes on without ever waiting, as a loop does whose answers are
all there, gives the thread back after 128 `co_await`s and the like, and goes on
once the ring has looked for what else has finished. It does not limit what a
coroutine computes between two of them. A `co_await` may so let other requests
run though it does not wait, but none runs between a `co_return` or `co_yield`
and what follows the `co_await` for it, unless that is one of a `WhenAll`. So a
coroutine must not await itself: all of its ends would be in one turn.

`ringwork/poll_ring.h` has `PollRing`, for a system that gives a program no
io_uring, as many do to containers or to all but root. It waits with poll(2) for
pipes, sockets and devices, and the rest goes to another `Io`.
`ringwork/make_loop_io.h` has `MakeLoopIo`, which makes a `Ring` where it can
and a `PollRing` elsewhere.

`ringwork/pool.h` has that one: `PoolIo`, through which one thread uses the
threads of a
[BlockingPool](https://github.com/eatnumber1/bedrock/blob/main/bedrock/blocking_pool.md)
of bedrock's. A call runs on a thread of the pool, and its coroutine goes on
where it was. The pool has as many threads as there are calls that block, so a
call may wait for a later one, as for a lock.

`ringwork/event.h` has `Event`, for what one request does and others wait for,
on any thread. `ringwork/inbox.h` has `Inbox`, through which the pool and the
events get their answers back to the thread that waits.

`ringwork/compute.h` has `Compute`, which waits for a call that uses a core. A
thread makes it once bedrock's `ComputeQueue` has room for it.
`ringwork/sequence.h` has `Sequence`, for coroutines of one thread that go on
one after another.

`ringwork/stack.h` has `Stack`, for a C library whose callbacks are to wait
([stack.md](ringwork/stack.md)). `ringwork/sqlite.h` has SQLite on it: each
query is a `co_await`, and while it waits for the disk or a lock, the thread
goes on ([sqlite.md](ringwork/sqlite.md)).

`ringwork/io.h` has `Io`, which carries the operations out. Tests use `FakeIo`
(`ringwork/testonly`), which finishes them in the order and with the results
that the test says, and `Choices`, which goes through every such order.

`ringwork/proof` proves `Shielded`, `WhenAll` and `Generator` for every answer
of the kernel, with crux-llvm and
[bedrock's proof rules](https://github.com/eatnumber1/bedrock#proofs). Each
proof fixes the order of the answers and the moment of a cancellation. It also
proves that a `PollRing` answers each operation that it holds once, and that a
`Stack` gives its call what each wait gave, and switches to the right place.

A cancellation asks for an early end and never drops anything: the kernel may
still write to a buffer, so each operation is waited for.

## Using it

Like [fusewire](https://github.com/eatnumber1/fusewire#using-it): name a commit
of this repository and one of [bedrock](https://github.com/eatnumber1/bedrock)
in `MODULE.bazel`, and copy the lines about the toolchain from the
[MODULE.bazel](MODULE.bazel) here. It needs Clang: with GCC a loop of `co_await`
deepens the stack where nothing is optimized.

## Building

`bazel test //...`, and with `--config=sanitize` for the address and
undefined-behaviour sanitizers, with `--config=tsan` for the thread sanitizer,
and with `--config=msan` for the memory sanitizer. With `--config=rtsan` a test
fails when a coroutine blocks its thread
([run_coroutine.h](ringwork/run_coroutine.h)). With `--config=remote` it is done
on BuildBuddy, whose key is in your `~/.bazelrc`
([buildbuddy.bazelrc](buildbuddy.bazelrc)); without it, on your machine.

Who can push here needs no key: the workflow `.github/workflows/run.yml` runs
one Bazel command on a pushed branch. Bazel is then on a runner of GitHub's, and
the builds and tests are on BuildBuddy.

```bash
gh workflow run run.yml --ref BRANCH -f command='test //...'
gh run list --workflow=run.yml --branch=BRANCH
```

With `-f commands='["test //a", "test //b"]'` instead, each command has a job of
its own, and four of them run at once.

[`instruction_counts_test`](ringwork/instruction_counts_test.cc) holds how many
instructions the usual uses of a coroutine take, without the kernel's, just
which system calls they make, how often they have memory from the heap, and how
much of it a waiting request holds, to [numbers in a
file](ringwork/instruction_counts.txt) ([how it
works](https://github.com/eatnumber1/bedrock#instructions-of-each-operation)).
When instructions or held memory change by more than 1%, or one of the others at
all, its failure has the command that corrects the file. For a number that
rises, the commit needs a line `Grows: ringwork/instruction_counts.txt REASON`.

Two of the tests are [bedrock's checks](https://github.com/eatnumber1/bedrock).
`style_checks_test` is its lint, which refuses a blocking call in the body of a
coroutine, and there a lock that blocks. (`co::MutexLock` is the one to hold
over a `co_await`.) `blocking_calls_test` follows what the coroutines of
`co::syscalls` call further down. `lint/` has the findings that are allowed.

## The rules

`AGENTS.md` has the rules of this project. It is generated: a shared rule is
changed in
[bedrock](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md),
and what is ringwork's own in `docs/rules/_agents.md`. To take newer rules, and
the checks that come with them, move the pin of bedrock in `MODULE.bazel`. After
either change:

```sh
bazel mod deps --lockfile_mode=update
bazel run //:shared_update -- "$PWD"
```

It also brings the files that are the same in every project that uses bedrock:
`bedrock.bazelrc`, `buildbuddy.bazelrc`, `buildbuddy.yaml`, `.mergify.yml`,
`.github/workflows/`, `.clang-format`, `.bazelversion` and `REPO.bazel`. Do not
edit them: what differs here is in `.bazelrc` and in `shared_files()` of
`BUILD.bazel`. `//docs/rules:agents_current_test` and `//:shared_test` fail
until that is done.

[Programs](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md#the-checks-of-the-files)
check some of the rules. Each build runs them on its C and C++, and CI runs them
on every file. To do that here:

```sh
bazel run @bedrock//checks:tree_checks
```

`source_checks.txt` lists what was there before a check came. It only shrinks.

CI also reads the commits of a pull request, with the
[Weakens check](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md#the-weakens-check)
(`weakens.conf` says what are tests here) and the
[checks of messages and lists](https://github.com/eatnumber1/bedrock/blob/main/groundrules/README.md#the-other-checks-of-a-range).

## Submitting a change

Changes reach `main` through [Mergify](https://docs.mergify.com/merge-queue/)'s
merge queue (`.mergify.yml`). When a pull request is reviewed and its checks
`//:presubmit` and `//:redundant_tests` pass, ask Mergify's API to queue it
(below). The queue tests it on top of `main` and of the pull requests ahead of
it, and submits its commits by a rebase: each keeps its message, but its id
changes. So it holds only its own commits, each fit for `main`.

[BuildBuddy](https://www.buildbuddy.io/docs/workflows-config) makes the check
`//:presubmit` (`buildbuddy.yaml`) on a saved machine, whose Bazel has read the
tree already; `main`'s run once a day keeps the machine fresh. A step that fails
lets the next ones run, and the last step lists those that failed. A pull
request from a fork gets no key and fails at once.

One step measures with `bazel coverage //ringwork/...` how many of the lines and
branches of `ringwork/` the tests run. It fails below
`ringwork/coverage_floor.txt`, and for a change that lowers that floor. When the
tests run more, raise it.

CI also fails for each line or branch of `ringwork/` that a commit adds or
changes and no test runs ([the rule](https://github.com/eatnumber1/bedrock/blob/main/docs/rules/style/never-lower-coverage.md)).
It passes over the files that the floor names as unmeasured. For a line that no
test can run, add a row to `ringwork/coverage_exempt_lines.md`.

```bash
curl -sS -w '%{http_code}\n' -X POST \
    https://api.mergify.com/v1/repos/eatnumber1/ringwork/merge-queue/pull/NUMBER/queue
```

202 says that the request is recorded. A pull request that is reviewed before
its checks have passed waits for that. In a cloud thread the environment adds
the key, and no thread sees it; russ's machine has none yet, and russ can
comment `@mergifyio queue` instead. The same call brings a pull request back
that left the queue for a failure that is not its own.

- A push [cancels the request, or takes the pull request out of the
  queue](https://docs.mergify.com/commands/queue/). Ask again once the new
  commits are reviewed. Dequeue a pull request before you close it (`POST` to
  `.../pull/NUMBER/dequeue`): GitHub reports no push to it while it is closed.
- A change of the base alone does not start `//:redundant_tests`. If a pull
  request is based on another one, change its base to `main` first and push
  then. If it is pushed already, close it and reopen it.
- CI fails if that rebase would give other files than the branch has, as when a
  merge commit resolved a conflict. Rebase the branch on `main` then.
- The queue takes no pull request from a fork, because its tests could read the
  repository's BuildBuddy key. Push its commits to a branch here, once you have
  read them.

## Licence

[PolyForm Noncommercial 1.0.0](LICENSE). A commercial use needs a licence of its
own; the file says whom to ask.
