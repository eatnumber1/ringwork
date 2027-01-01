<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Lines that no test can run

CI refuses a changed line or branch that no test runs, unless a row here has its
file, a part of its text and the reason. The text `(no coverage record)` stands
for a whole file that no measured program links. Write a `|` in a cell as `\|`.

## Exempt changed lines

| File | Text of the line | Reason |
|---|---|---|
| `ringwork/proof/stack_steps.h` | `static void CallOf(StackSwitch &stack) { stack.call_(); }` | only the proofs of the stack call it, in their stand-in for the switch |
| `ringwork/proof/stack_steps.h` | `static void HasBegun(StackSwitch &stack) { stack.begun_ = false; }` | only the proofs of the stack call it, in their stand-in for the switch |
| `ringwork/proof/proof_only/glibc_stack_stubs.cc` | `(no coverage record)` | the proofs alone link it, in the place of the C library |
| `ringwork/sqlite_commit.cc` | `return now.ok() && *now != before_;` | `Begin` has found the log, and SQLite refuses to leave WAL mode within a transaction |
