#### 10.2.3 Multicore: threads and the rules per thread

The multicore model (threads, queues and ownership) is in §16
(`16-architecture.md`); this section keeps the rules that apply.

- **Schedulers.** `N` defaults to `agc_sys_parallelism()` (libuv's
  `uv_available_parallelism`, which respects CPU affinity); `--schedulers N` or
  the variable `AGENTICA_SCHEDULERS` sets it (the flag rules are in
  `08-loader-and-cli.md`, the cases that force one scheduler in §16.9,
  "`--schedulers N`"). `--schedulers 1` gives the N=1 order, which still depends
  on timer and pool timing. `--seed` does not imply one scheduler; at N>1 only
  per-task random values repeat (7.4). The thread split and shared queue are in
  §16.2–16.3.
- **Run queue, idle schedulers and waking:** §16.3 and §16.4 (results are
  published before the task is enqueued). The park and wake protocol below
  handles races while a task is still parking.
- **Cancel and stop flags.** The task's cancel flag and the run's stop flag are
  atomics. The scheduler reads them at the end of each turn, never on the `STEP`
  paths (§10.2.1, One counter for both budgets), so the fast path touches no
  atomic. A cancel or stop takes effect within one turn budget. A task that a
  cancel finds on a turn is ended by its own scheduler at the end of the turn,
  so no signal crosses schedulers (the `vm->yield` of the canceller's scheduler
  is for the canceller's own task).
- **Park and wake protocol.** Each task has an atomic state (`agc_task_state`):
  READY (in the run queue), RUNNING, PARKING, PARKED, WOKEN or DONE. To park,
  the task sets PARKING before it registers its wait (before it posts its start
  request, joins a waiter list, or registers on another task's result). It then
  re-checks its wait condition and its cancel flag. If either is satisfied, it
  unregisters and goes back to RUNNING with one CAS that accepts PARKING or
  WOKEN. A posted request cannot be recalled, so for a job "unregisters" means
  the task detaches it, and the job runs to its end (§16.11). If the outcome
  (§16.5) is already set, the task consumes the job instead. Otherwise it CASes
  PARKING to PARKED. Registering on another task's result is done under that
  task's lock, and fails if the result is already published. A waker acts only
  on PARKING or PARKED. On PARKING it CASes to WOKEN and queues nothing, so the
  task sees WOKEN and re-checks at once. On PARKED it CASes to READY and pushes
  the task on the run queue. A wake that finds any other state is stale and
  dropped. A scheduler that finds WOKEN at the end of the turn queues the task
  itself, and `run_task` sets RUNNING when a turn starts. A resumed task
  re-checks its condition, so a wake is only a hint. No wake is lost, and a task
  is queued at most once. Which waker wins is in §16.5. One more party takes
  a PARKED task: the sweep after a collection (§5.3, `young_sweep`) CASes it
  back to PARKING, evacuates its young chunks and publishes the park again as
  the end of a turn does, so wakers, cancellers and a pending timer treat it
  as a task whose turn has not ended yet.
  In `vm/task.c`, `agc_task_parking` marks the task PARKING before the builtin
  registers anything (`agc_io_start_then` marks before the job exists), and
  `agc_task_unpark` takes it back to RUNNING when the wait turns out to be
  unneeded; `agc_task_park` only says that the turn ends in a wait (§16.9,
  "Atomic task states"). A task that parked on a job has `parked` set, and
  `resume` takes the job's result and writes it to `park_reg` whichever way the
  task got there, so for the job path the waker never writes the register; a
  retry park runs the builtin again. The re-check of the wait condition belongs
  to each builtin.
- **Channels.** A channel's ring and waiter lists change under the channel's
  lock (§16.9, "Channel and timer locks"), never held across a park. Ring growth
  allocates and copies the slots under the lock: an accepted exception, bounded
  by the capacity and charged as turn cost. A growth of an unbounded channel
  copies every value it holds under the lock, so the lock hold grows with the
  backlog; the doubling copies each value about once on average. The allocation
  raises nothing (out of memory ends the process), and a collection it starts
  takes no channel lock. The lock orders the write of a value before its read on
  another scheduler. The waiter's deadline is a timer of the task (§16.9,
  "Timers"), a second waker beside the wake or hand-on: the state CAS lets one
  win, and what the loser leaves is passed on (§10.2.2, Channel waits). Each
  task also writes its `awaiting` field before it parks, under the lock (Park
  and wake protocol), so two tasks that close a cycle at the same time cannot
  both miss it: the second to take the lock sees the first's field.
- **State split.** `agc_runtime` (shared), `struct agc_vm` (the scheduler) and
  `agc_task` hold what §16.9, "The context split", lists. With N=1 the `fail`
  jmp_buf is per scheduler (the only `setjmp` is the scheduler's own), and the
  stream locks and `rt->sync` are solo until `agc_share` (§16.9). With N>1:
  - The runtime is read-only after start-up (`program` with its constants,
    except the Globals table below; `args`; `cwd`; `no_files`; the config),
    except the shared fields under rules: the atomic `steps_left` (10.2.1,
    Quotas), `young_taken` (the bytes of the young chunks of the tasks that
    can run, §5.3: relaxed adds and subtractions by the scheduler that runs
    the task, and a read that only picks when to evacuate, so a stale value
    costs nothing), `young_parked` (the tasks parked with young chunks,
    under `sync`; `young_swept`, the collection count that one scheduler
    moves on by a CAS to sweep them; `agc_task.young_listed` is an atomic that the parking
    scheduler sets and the sweeping one clears), `outcome` (set once by a
    CAS, 6.2), `out` and `err` (one
    lock per stream, see Output) and `sync`, the one lock of the task tree
    and the other shared state (§16.9). Stdin (`in`) is a handle on the I/O
    loop.
  - The `std/logger` registry (`log` in the runtime, `vm/logger.c`) holds the
    global level, the lowest handler rank and an array of (name, rank, handler)
    in the GC heap, reached only by the `LogRegistry` builtins. It is the
    language's one piece of global mutable state and is a field of the runtime,
    not a `static`. With N>1 `rt->sync` guards each `LogRegistry` builtin that
    writes or reads the array (its rows are marked `shared`). The level, the
    lowest rank and the floor are atomics that the writers change under the
    lock, so `level`, `lowest` and `floor` are leaf rows that read one each
    without it. `install_default` is one native call, so the check for level -1
    and the writes cannot interleave with another task.
  - The I/O thread owns the loop, the inbox (§16.4) and the resource registry
    (which has its own leaf lock, §16.9).
  - Per scheduler: the turn counter, the running task's context and
    `young_pool`, the young chunks that its tasks let go (§5.3), which only
    the thread that runs the scheduler reads and writes. Per task:
    the registers and frames, `random` (7.4), the `fail` jmp_buf target (armed
    on the thread that runs the turn), the string cursor cache, and `parked`.
  - A runtime diagnostic or `System.exit` on any scheduler ends the run (6.2):
    the schedulers stop and the exit path (§14.4) runs on the I/O thread after
    it has joined them (§16.9, "Threads").
- **I/O ownership.** Handles stay on the I/O loop, and so does the state that a
  socket's callbacks touch, so a socket needs no lock (§16.2, §16.4, §16.9).
  Stdin is a handle like any other: each read stays whole, because the input
  keeps a FIFO of waiting readers and serves one read at a time. No OS mutex or
  spinlock is held across a park.
- **Output.** Streams to one target share a buffer, FIFO and lock, with the
  loop as sole writer. For N>1 a short lock protects each access and is never
  held across a park. Blocking fallbacks (§14.1) hold it across writes, retry
  short writes and `ferror`, then drop writes once the outcome is set. The final
  `vm/launch.c` diagnostic is exempt. Only interleaving order between tasks is
  not repeatable (§16.8).
- **The I/O thread blocks in its loop.** With nothing to do it blocks in
  `uv_run(UV_RUN_ONCE)`. The inbox's `uv_async_t` is ref'd while schedulers run,
  so the loop stays alive with no other handle, and a request calls
  `uv_async_send` on it. At the end of the run it is unref'd, so an in-process
  harness can close the loop. The real binary ends with `_exit` and closes no
  loop (§14.4: the real binary closes none). With N=1 there is no inbox handle,
  and the "no active handles" check of 10.2.1 still holds. `agc_io_share` makes
  the inbox (§16.9, "The inbox"). The stall check (§16.9, "Stall") never uses
  `uv_run`'s return value.
- **GC.** The build flags and the thread registration rules are in §11. The
  schedulers register with `agc_gc_thread_enter` and leave with
  `agc_gc_thread_leave`; the main thread calls `agc_gc_allow_threads` once after
  `agc_init`, which also starts the mark threads (never with N=1). The libuv
  pool threads and the Windows stdin reader stay unregistered on purpose: they
  touch only `malloc` memory. The runtime struct is GC memory, reached from the
  `agc_vm` that stays on the main thread's stack for the whole run. Where GC
  pointers may live is in §16.5, "GC rule". Collections stop the world; that
  cost is accepted. Boehm stops threads with signals installed with
  `SA_RESTART`. The VM's syscall paths retry on `EINTR`, and libuv signal
  handling (`uv_signal_t`) must never take Boehm's suspend and restart signals.
  On Windows Boehm stops threads with `SuspendThread`, so a stopped thread may
  hold the `malloc` heap lock, and the collecting thread must not `malloc` until
  the world restarts. Its mark phase calls `signal(SIGSEGV, ...)`, and the UCRT
  allocates a thread's signal table at that thread's first `signal` call, so
  every thread calls `signal` once before it registers (`own_signal_table` in
  `vm/value.c`).
- **No mutable global state in `vm/`.** Every mutable `static` or global
  variable goes into the runtime, scheduler or task struct. Lazy one-time init
  uses `pthread_once` or happens at start-up. `make vm-lint` enforces this with
  clang-tidy's `cppcoreguidelines-avoid-non-const-global-variables` on `vm/*.c`
  and `vm/*.h` (`vm/tests/.clang-tidy` turns it off for the C tests). The check
  does not see function-local `static` variables. The exceptions that stay are
  marked `// NOLINT(cppcoreguidelines-avoid-non-const-global-variables)` (`rg
  NOLINT vm/`) or are function-local: the `AGC_NO_GC` block tracking and the
  fuzz harness (single-threaded builds), the stop state of `vm/loop.c`
  (lock-free atomics and the wake handle, since a signal handler gets no
  context, 10.2.2 Stop signals), the system trust store of `vm/tls_trust.c` (a
  `CRYPTO_ONCE` and a list filled once and read-only after, shared by every
  runtime), `current_site` of `vm/ffi.c` (a `_Thread_local` pointer to a
  record on the C stack of a native call, since a callback gets no context but
  its own data), the two `_Thread_local` pointers of `vm/nursery.c` (the
  young space of the task that the thread runs and the pool of its scheduler,
  which the allocator reads with no context) and its atomic count of the
  bytes held as young chunks (read by the collector's callback, which gets no
  context), the ranges of the young check
  mode in `vm/nursery_posix.c` (changed under the collector's lock; read
  without it by a fault handler, which gets no context, and by the stale-root
  check, which reads atomic slot numbers without it and the range of a slot
  under it), and three of `vm/value.c`: the
  record of the collector's event callback for the `gc` trace (the pauses and
  the heap in use) and the live estimate the same callback sizes the heap from
  (both written with the collector's lock held, since the callback gets no
  context), and the `_Thread_local` allocation counts of each thread (integers
  only).

  `setenv("UV_USE_IO_URING", "0", 0)` runs once at start-up (`agc_io_init`,
  before any loop exists), since `setenv` is not thread-safe. `agc_io_init`
  returns whether it set the variable, and `vm/launch.c` keeps that in the
  runtime (`drop_uring_env`) for `Process.spawn` (10.4). It runs once per
  process, also in the single binary, whose two runtimes share the result.
- **Values are immutable**, so tasks on different schedulers share them without
  locks or copies (§16.7). Any in-place mutation inside the VM (caches, updates
  in place when a value is known to be unique, the faster lists of §17)
  must be proven unshared or made atomic. Future mutable structures must use
  locks and atomics. The `ATS` tables (the grammar's "Shared tables") are
  built so: a table is a hash table whose writes take a read-write lock, one
  of 64 picked by the table's address, so a write is alone (`vm/ats.c`,
  `vm/sync.c`). A write holds the lock for its own length, raises nothing
  under it and does not yield. A read takes no lock and writes no shared
  memory (a seqlock): a write makes the table's sequence number odd, then
  even, and a read that saw it odd or changed throws away what it loaded and
  tries again, then takes the read lock after 8 tries. Every word a read
  loads without the lock is an atomic: a value is two words, which a read may
  load from two writes, and such a torn value is never used. A rebuild or a
  clear publishes a new block of arrays and leaves the old one as it was for
  the readers still in it, which keep it alive for the collector. Readers of
  one table scale with the schedulers (8 tasks, Int keys, 8 schedulers: 0.73
  s, against 2.2 s with a read lock and 0.92 s for the lock-free trees before
  it; `benchmarks/programs/ats-int-readers.agc`). Writes to one table do not
  run in parallel.
- **The Globals table** (module constants, the grammar's `Module constants`
  section) is the one place a loaded program is written (`agc_program.globals`).
  The loader lets only the entry function write it, in code with no backward
  jump, and refuses any call or closure of the entry in a file with slots (§8).
  So each `GLOBAL_SET` runs at most once, in the main task, before it tail-calls
  `main`, and then the table is only read: it needs no lock and no atomic once
  the other schedulers start. The entry of a front-end file runs only pure
  builtins, so it spawns no task. A hand-made entry could spawn a task before
  its last write, so a run with N>1 starts no second scheduler until the entry
  has handed over to `main` (its first `TAIL_CALL` or `RETURN`; §16.9,
  "Threads"). A slot is a 16-byte value, so per-slot ordering would not stop a
  torn read.
- **Order of work.** The task fixtures run as a stress test with `--schedulers
  4`, under TSan when available (§16.9, "TSan covers the shared code"). ASan and
  TSan, both without GC, cover memory errors and races in the scheduler code.
  The GC-threaded build is covered only by a GC-stress run with `--schedulers
  4`. The parity rule stays black-box (1): with N=1, exit code, stdout, program
  stderr and diagnostic codes match the goldens. The differential, bytecode and
  golden tests, the `--max-steps` sweep and the seeded runs all run with
  `--schedulers 1`.
