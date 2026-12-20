# Add a C builtin or a trace point

Read before adding or changing a builtin implemented in C, or a trace point.

Read first: `references/vm.md` and `references/vm-c.md`.

## Add a C builtin

0. Name it. A builtin of a family (`FAMILIES` in
   `compiler/catalog/builtins_data.agc`) is a row (in `builtins_<module>.agc`)
   named `Family.Member.fn` (`OpenSSL.Cipher.aes_256_gcm_encrypt`), and its
   implementation key is that name (plus `.bytes` for a byte row). A new member
   is only its rows, or a type named `Family.Member` in `RECORDS`, `ENUMS` or
   `OPAQUE_TYPES`; `FAMILY_MEMBERS` (`builtins.agc`) derives the members. The linker turns
   `Family.Member.fn(...)` into a call of that row (`modules/resolve.agc`,
   `rewrite.agc`). A new builtin never adds a name to `RESERVED_TYPE_NAMES`:
   put it in a family or an existing namespace. A new family (one name in
   `FAMILIES` and `RESERVED_TYPE_NAMES`) needs its own issue.
   A new family also reserves the name for constants: search the `.agc` files of
   the organization for it first. `make cchecker` runs cchecker from a pinned
   tag, so if cchecker uses the name, release it first (#2342). A second name
   of a function goes in `FUNCTION_ALIASES` (`builtins.agc`), which the linker
   resolves, not in a second row.
1. `compiler/lower/lower_tables.agc`: add the key to `VM_BUILTINS` (a call of
   any other builtin is `LOWER-UNSUPPORTED`), and a builtin record the VM
   builds to `BUILTIN_STRUCTS` (`STRUCT_NEEDS` for the records it contains).
   Lowering emits `call-builtin` with the catalog's implementation key and
   arity (the full one: a call that leaves out a defaulted parameter gets the
   default filled in, so the C entry never sees a short call). The import
   table carries the implementation key, not the written name: `puts` and
   `IO.puts` both import `"puts"`. List and map literals above
   255 elements (`MAX_CHUNK`) lower to `List.concat` and `Map.put`; the loader
   rejects `MAP` with more than 255 pairs. The type argument of `JSON.decode`
   and `JSON.schema` lowers to a String constant with the struct's linked name;
   a struct without JSON field types, such as `HttpWire.Header` or a struct that
   contains one, is `LOWER-UNSUPPORTED`.
2. `vm/builtins.c`: add the entry under that key and arity.
3. Add a fixture to `tests/fixtures/vm/` for the happy path and for each
   runtime code or span the builtin can raise; add a loader assert if the import
   rules change. The fixture sidecars (`.stdin`, `.args`, `.env` and `.channel`)
   are described under the golden harness in `references/vm-build.md`.
4. A blocking builtin checks its arguments, fills a `malloc`'d
   request (no GC pointers: a value it needs is escaped and kept by the
   job's context; strings through `agc_cstr` or a `malloc`'d copy, never a
   pointer into a value, which the task's evacuation frees:
   `docs/vm/05-values-execution-builtins.md` §5.3), and calls
   `agc_io_start` with an `agc_io_kind`: `work` runs in the libuv pool
   and may only do system calls on that request; `done` and `expired`
   run on the interpreter thread and return the value (built only from
   work that ran: a cancelled job's `work` may be skipped, as the `ran`
   flag in `vm/ffi.c` records); `drop` frees a request
   whose timeout already fired; the optional
   `cancel` half (last field, external kinds only) says whether a
   detached job (its task was cancelled) may end through `drop`, at
   the cancel or at its deadline; leave it NULL unless the request can
   stop without closing the task's handle. It returns any
   value; `CALL_BUILTIN` then parks the task (`task->parking`) and the
   scheduler runs others; the result lands in the call's register when the
   task runs again. A builtin that must wait and then re-check (stdin,
   `Task.await`) calls `agc_task_park(vm, true)` (retry): `CALL_BUILTIN`
   keeps the arguments and re-runs the call on wake. A builtin that must
   call its block and also park between the calls (`File.each_line`) is a
   stepper: its state struct starts with an `agc_stepper` whose `step`
   function and `evac` hook are set (the hook gives an evacuation every value
   of the state, `agc_stepper_holds_none` when it has none; the state itself
   is made with `agc_alloc`), the builtin calls
   `agc_task_stepper(vm, &state->stepper)` and returns, and `CALL_BUILTIN` pushes a native frame on the block (the
   builtin's last argument). Each time the frame runs, `step(vm, self, last)`
   returns `AGC_STEP_CALL` (call the block with `value`, or the `fn` the step
   names; `AGC_STEP_CALL2` passes `second` too), `AGC_STEP_WAIT` (it started
   a job, so the task parks), `AGC_STEP_YIELD` (only after `agc_step_turn`,
   which counts a step of the stepper's own work, said the turn is over) or
   `AGC_STEP_END` (finish with `value`); `last` is the block's result or the
   finished job's result. A stepper that loops without calling a block
   (`vm/lazy.c`) counts each item with `agc_step_turn`, charges the rest of
   its work with `agc_charge` and yields when `agc_turn_charge` says so, so it
   never holds the scheduler past its turn. Steps run under `rt->sync` unless
   the stepper sets `unlocked`: it touches shared lists only inside sections
   it locks itself, parks only from inside one, and returns with them closed
   (`resume_stepper` checks the depth). Every `Lazy` terminal sets it; over
   `File.foreach`, `ch.lazy` or in `write_lines` it locks the reader, the
   receive and the writer. `escaped` is set by a failed `TRY_STEP` in a
   callback (a `try` in a `Lazy` block); only `vm/lazy.c` reads it, and only a
   stepper with `lazy` set (every `Lazy` terminal) takes it: below any other
   native frame a failed `TRY_STEP` is `RUNTIME-INTERNAL`. A stepper
   whose builtin has no block sets `no_block`, else `start_stepper` checks
   that the last argument is a function.
   Use `List`-style native frames for pure callbacks and a plain blocking
   builtin when there is no block. Every table entry has a `cost`
   (`AGC_COST_NONE` or `AGC_COST_SIZE`, `docs/vm/10-io-scheduler.md` §10.2.1,
   "Builtins"): a builtin whose work grows with its input takes `AGC_COST_SIZE`
   or charges `agc_charge` from inside; never touch `steps_left` for that. CPU
   work with no wait (`OpenSSL.Digest.sha256`, a sort) stays on the scheduler
   with that cost; the libuv pool is for blocking calls. Work that grows faster
   than linearly (a product of lengths, backtracking) is a stepper like
   `vm/regex.c`: it yields between turns and honours `--max-steps`, which turn
   cost alone does not stop; test it with counted resumes, not wall-clock time.
   The last field, `leaf`,
   marks a plain C call that never parks, starts a stepper or a block, charges
   turn cost (a map lookup charges for a String key) or counts a step:
   `CALL_BUILTIN` stores its result and skips the generic tail. A leaf row is
   not `shared`, has `AGC_NATIVE_NONE` and `AGC_COST_NONE`
   (`vm/tests/sync_test.c`), and the sanitizer and GC-stress builds abort on a
   leaf call that breaks the rule (`AGC_LEAF_CHECK`). Read the function and what
   it calls before marking a row; when unsure, leave it `false`. State goes in
   `vm->rt` (shared runtime), `vm` (the scheduler) or `vm->task`. Check
   `vm->rt->no_files` first in file builtins and in `TCP.connect` and
   `TCP.listen`, so the fuzzer never touches the disk or the network, and then
   the `--deny-*` flag of the family (`rt->deny_fs`, `deny_net`, `deny_env`,
   `deny_run`), returning its `denied: --deny-X` error (kind `denied.X`:
   `AGC_KIND_DENIED_FS`, `_NET`, `_ENV`, `_RUN`) before anything is opened.

Rules for the C code:

- The catalog (`compiler/catalog/builtins_<module>.agc`) stays the source of keys
  and arity; the loader resolves each `(key, arity)` against the C table.
- Check argument tags generically from the table; check list and map
  elements when you touch them.
- Fail with the documented diagnostic code (its `site/content/library/`
  page), at the call span or `span + 1 + i` for argument `i`, with a clear
  message.
- Bounds, overflow, recursion and failures: the writing rules of
  `references/vm-c.md`.
- Strings reach the OS or a library only through `agc_cstr` (a `malloc`'d copy,
  NUL terminated, NULL on an embedded NUL so the caller returns its error
  message; the caller frees it, usually with its request). Every String
  constructor validates UTF-8 or decodes with U+FFFD. Build a String with
  `agc_make_string` (copies) or `agc_new_string` and fill every byte before it
  is stored anywhere.
- Debug text of a String (`inspect`, and later map-key, `index_of` and
  conversion messages) always goes through `agc_write_form`; never write a
  second escaper.
- Builtins never call the interpreter. Callback builtins are resumable
  native frames. A builtin must not keep `args` across anything that pushes a
  frame or grows registers.

## Add a trace point

`AGC_TRACE(tr, AGC_TRACE_IO, "start job=%" PRIu64 " kind=%s", id, name)`,
with `tr` a `const agc_trace *` (`&vm->rt->trace`, or the copy in a
`malloc`'d struct whose libuv callbacks have no runtime). Lines are `event
key=value ...`, at events only, never per instruction. When a trace needs
work first (a clock read, a GC getter), guard it with `AGC_TRACE_ON` or put
it in a small `trace_*` helper that returns early. Rules (a trace point
must never crash or change the run):

- The format is checked by `__attribute__((format(printf, ...)))`; only
  `d`, `i`, `u`, `x`, `X` (with `hh`, `h`, `l`, `ll`, `z`, `j`, `t`), `%s`,
  `%.*s` and `%%` are supported; anything else (`%c`, `%p`, floats, widths,
  flags) still compiles but ends the line with `?`. `vm/tests/trace_test.c`
  has one case per supported conversion; add one for any new conversion.
- Text goes through the escaper (plain, or JSON-quoted when empty or when it
  has a space, `=`, `"`, `\`, or a control byte). An `agc_string` or any
  (pointer, length) data is `%.*s` with `agc_trace_len(bytes)`, never `%s`.
  Trace only memory the code owns at that moment (trace a path before it is
  freed).
- No `FILE *`, stdio, locks, shared buffers, `malloc`, GC allocation or GC
  callbacks; `agc_trace_emit` saves and restores `errno`.
- Trace code only reads state: no steps, no turn cost, no change to when
  tasks switch. Bookkeeping that exists only for a trace (a job's start
  time) is set only when the category is on.
- Never trace from a real signal handler or from a libuv pool `work`
  function; libuv callbacks (`uv_signal_t` included) run on the loop thread
  and may trace.
- A new category gets a bit in `vm/trace.h` and a name in `category_names`
  in `vm/trace.c`, the regex in `tests/test_vm_trace.py`, and the list in
  `docs/vm/08-loader-and-cli.md` §9.
- `profile` is not an event category: `agc_profile_start` and
  `agc_profile_report` (`vm/profile.c`) own its counters, `interp.c` counts
  through the `profile_*` hooks (out of line and cold, and only in the copy of
  `turn_loop` that has `profiling` true), and a new hook goes in the same way,
  so the plain copy keeps its code. The per-instruction opcode and pair counts
  (`profile_op`) are inline under `if (profiling)` instead, since a call per
  instruction would slow the profiled run. Measure a change of the loop on more
  than one link layout (`docs/vm-benchmarks.md`): the same code moves by 10 %
  with the order of the objects.
- `System.Profile.measure` with the profile on is a
  stepper (`agc_profile_measure_step`, which `frame_code` recognizes); its
  `measures` list on the task is checked against the frames
  (`agc_frame_runs`), so a block that a runtime error ended leaves no stale
  entry. Off, it calls `agc_task_call_block`: `start_stepper` calls the block
  with no native frame and counts the same one step.
- Every test file that starts the VM itself removes `AGENTICA_VM_TRACE` and
  `AGENTICA_VM_TRACE_FILE` when it loads (the Makefile `unexport`s them).
