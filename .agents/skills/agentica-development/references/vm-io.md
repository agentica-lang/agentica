# VM loop, stdin, stdout and files

Read first: `references/vm.md` and `references/vm-c.md`.

## Event loop and jobs (`vm/loop.c`)

Only the thread that owns the loop calls `uv_run`: the scheduler with N = 1
(through `agc_io_poll` in `vm/task.c`), the I/O thread with N > 1. libuv
callbacks only set flags and queue the task. The files that may include `uv.h`
are the `only 'uv\.h'` list of `vm/tools/check-layers.sh`; locks, threads, the
clock and small system calls go through `vm/sys.h` instead
(`docs/vm/15-layers.md` §15.1). `rg 'agc_io_|agc_loop_' vm/*.h` lists the API.
Rules:

- At N > 1 a libuv step goes through `agc_io_call` or `agc_loop_call`, since
  `agc_io_uv` aborts off the I/O thread. A step posted from a hook with no VM
  (`release`, `drop`) uses `agc_loop_call`. `agc_io_here` is true where a posted
  step runs at once (N = 1): the test of a service's fast path.
- `agc_io_init` sets `UV_USE_IO_URING=0`. `agc_io_run_for` runs the loop once
  for at most N ms (one reusable timer). A loop with nothing alive is not run
  (`alive_required`).
- A job's outcome is set once by CAS from PENDING (DONE, EXPIRED or CANCELLED).
  Its holders (owner, wait piece, ready list, each request in flight) are
  counted; the last holder moves it to the loop's dead list, and `sweep` (loop
  thread only) frees it after its timer closed. A START that finds `ended` set
  starts nothing.
- `agc_io_start`: one `uv_queue_work` job plus an optional timer per blocking
  call. A kind needs `work` or `external`; a bare deadline is a task timer.
  `agc_io_poll` runs `uv_run` NOWAIT or ONCE and wakes the ready list. A
  non-empty ready list is drained even when the loop has nothing alive, and
  makes the run NOWAIT. `agc_io_finish` runs `done` or `expired` when the parked
  task runs again, and first hands a held handle to the head waiter
  (`next_owner`).
- `agc_io_detach`: a cancelled task's job runs `done` between turns and drops
  the result (a process keeps its handle: `keep_detached`). It never runs
  `expired`, so it never closes a task's handle. A kind's optional
  `cancel(vm, data, context, deadline)` half, refused on pool kinds, may end it
  early through `drop`. A queued job is never swept. `agc_io_detached` is a job
  with no task (a crashed task's file close).
- A pool job whose length scales with its input checks `rt->over` and a
  per-op stop flag once per block, and on a stop cleans up and never commits;
  a write job that commits at the end gets `AGC_JOB_FLUSH`. A timeout, a
  cancel or the end of the program must not leave it running or its temp file
  behind (`docs/vm/14-core-invariants.md` §14.1).
- `drain` pops the jobs ready at its start one at a time. A long jump out of the
  flush (a `done` half that calls `agc_fail`) loses only the job in hand.
- `agc_poller_*` owns a descriptor that can wait forever (`uv_poll_t`; close
  closes the descriptor). A pool job's `more` step (`agc_io_start_then`), run on
  the loop thread, may keep the job waiting until `agc_io_ready`; its `on_loop`
  flag makes its `expired` and end-of-run paths treat it like an `external` job.
- `agc_io_close` is for in-process harnesses, the fuzzer and C tests only; it
  runs `uv_run` NOWAIT so callbacks still fire.

## Handles and ownership

- `agc_own` records a handle's owner and close, and puts it on the owner task's
  list; it sets no owner outside a turn. `agc_hand_over` moves it to another
  task. `agc_close_owned(vm, t)` closes what a task still owns when it ends.
- `agc_handle_wait` is the per-handle FIFO lock. A caller takes it as
  `next_owner` or when free, else queues and parks with retry on its own task
  timer. A cancelled waiter leaves the FIFO; a cancelled `next_owner` passes the
  lock on. A `closing` handle lets every caller through, so the builtin returns
  its closed error.
- Handles and requests are `malloc`'d and stay owned until their `uv_close`
  callback. Either the GC resource stays in the registry until then, or the
  native state counts its pending close callbacks and users and frees itself
  when both reach zero. With that count, `close` may unregister at once (as
  `Process.close` and `TCP.close` do). Request buffers stay owned by the request
  until its callback. Handles and descriptors are non-inheritable.

## Stop, flush and exit

Order and rules: `docs/vm/10-io-scheduler.md` §10.2.2, "End of run", and
`docs/vm/14-core-invariants.md` §14.4. The functions, in order:
`agc_launch_settle`, `agc_launch_exit`, `agc_processes_stop`,
`agc_io_children_stopped`, `agc_io_goodbye`, the stream flush,
`agc_io_flush_files` (under a fresh `setjmp`), `_exit`.

- `agc_io_watch_stop` handles the stop signals. The global `stop` (`NOLINT`)
  holds lock-free atomics: first signal, second, and `held` until the children
  are stopped; a second signal ends the VM at once, except while `held`.
- `check_stop` (`vm/task.c`) ends the run between turns through `agc_stop`
  (`vm/interp.c`); `agc_write` and `agc_flush` also call it on `EINTR`.

## Files (`vm/files.c` and its adapters)

- Platform adapters (`vm/process_os.h`, `vm/duplex_os.h`, each with `*_posix.c`
  and `*_windows.c`) own the command search rules of `Process.spawn` (what
  counts as a path, the PATH split and quotes, the `.exe`/`.com` allowlist with
  no PATHEXT, the names refused) and the ends of a child channel (two pipes,
  `AGENTICA_CHANNEL=3,4`, and the one-socket `3` that POSIX still takes).
  `duplex.c` keeps framing, limits, locks and timeouts. The read of a child's
  stdout beside libuv for `Process.read_available` is POSIX only.
- `vm/files.c`: the `File`, `Dir` and `Path` builtins (`agc_file_builtins`,
  shared with Windows; `docs/vm/02-reference-behavior.md` §2.8). `vm/file_io.c`
  is the synchronous libuv filesystem adapter, with no VM state, run in pool
  jobs. `vm/file_windows.c` converts Windows paths and maps OS errors.
  `vm/tree.c` is the no-follow tree walk behind `Path.remove`.
- Argument checks run in a fixed order: for a handle, the arguments and timeout,
  then the lock, then the open and mode. Each request is a `malloc`'d `op`; its
  `work` half runs in the libuv pool.
- A handle has a read buffer or a 4096-byte write buffer. An append goes in when
  it fits; otherwise the write stays pending with the new bytes. Flush, close
  and the end of run write it.
- `File.read_line` returns a whole line that the read buffer already holds
  with no job; only an incomplete line, a line over `LIMIT` and the end of the
  file start the job (one `CHUNK` read fills the buffer for many lines).
- `File.seek` runs `lseek` (`_lseeki64` on Windows) on the scheduler under the
  handle lock, with no job, for regular files and non-polled devices only.
- The waiting rule. `probe` runs after an `O_NONBLOCK` open (`fstat` plus an
  `epoll_ctl` probe). Regular files, block devices, and devices epoll refuses
  with `EPERM` go to the pool, set blocking. Other probe errors, or a failed
  `agc_poller_open`, are the call's error. Pipes, FIFOs, terminals and other
  pollable devices stay non-blocking on an `agc_poller`: `start` tries `step` on
  the loop, then parks on `poll_io` (an `external` kind), whose `ready` repeats
  `step`. `ready` repeats the step on a hang-up, so a reader that left gets
  `EPIPE`. Whole-file calls reach this through `agc_io_start_then`'s `more`.
  `stop` is the `cancel` half, called only in the loop phase.
- A timed-out close drops the bytes it already sent. A close sends the buffer
  only for a writable state, so closing a read FIFO that holds read-ahead lines
  is `ok()`. `close_file` holds the handle as the close job's context. `closed`
  stores an error result, wakes the lock waiters and calls
  `agc_task_close_done`, so `File.close` on a closing handle waits for the lock
  and returns that result. The end-of-run flush of a polled file is a detached
  `poll_close_io` job.
- `private_pipe` refuses, as not a regular file, a path that reopens a pipe the
  VM made (one not in `rt->inherited`, the pipes found at start-up before libuv
  and the trace file). Reading libuv's signal lock pipe once stole its token and
  deadlocked the next `uv_signal_*` call with every signal blocked.
- Inherited pipes (`bash <(...)`, `/dev/stdin`, `/dev/stdout`,
  `/proc/self/fd/1`, ...) stay reachable. `names_output_fd` refuses only the
  descriptor `vm/output.c` reopened for stdout or stderr, found through
  `/proc/self/fd` or `/proc/thread-self/fd` by device and inode. A child can
  still open `/proc/<VM pid>/fd/N`: the check covers the program's own file
  calls only. `owns_st` marks the request that frees the file state.
- `File.open(path, "temp")` (`OP_OPEN_TEMP`) is `create_private` whose state
  keeps `temp` and the device and inode of the new file: `work_close` and
  `free_state` ask `temp_named` before the descriptor closes and then call
  `remove_temp`, which unlinks the path only if it had that identity (a
  `Path.replace` of the path first keeps the file). Best effort: a swap of the
  path between the check and the unlink loses the new file; only `File.close`
  reports an unlink error.
- BDD driver builtins (`File.open(path, "create_private")`, `File.try_lock`,
  `Path.remove`, `Path.rename`, `Path.real`, `File.lstat`, `Dir.mkdir_private`)
  are pool jobs with the rules of `docs/vm/02-reference-behavior.md` §2.8. Keep
  their order of checks: the handle's own lock wait first, and a poller handle
  (pipe, FIFO) is refused by `File.try_lock` at once. `Path.rename` never
  replaces and has no cross-volume fallback. `Path.remove` repeats on `EINTR`, a
  missing path is success, and `EISDIR` calls `agc_remove_tree`.
- `File.each_line` and `File.foreach` share `agc_line_reader` (`agc_lines_new`,
  `agc_lines_next`, `agc_lines_stop` in `services.h`), a state machine that a
  stepper drives one line at a time (`lines_step`; for `foreach`, the terminal
  of `vm/lazy.c`, which takes `rt->sync` only around `agc_lines_next`). It reads
  one `OP_READ_BLOCK` at a time into a buffer of `buffer_bytes + 1` bytes; each
  read is clamped to `buffer_bytes`, and the spare byte tells a last line of
  exactly `buffer_bytes` from a longer one. `scan_line` (shared with
  `read_line`) strips one `\r`; a last line without a newline is returned at
  EOF; more than `buffer_bytes` pending with no terminator fails with
  `filesystem: line exceeds buffer_bytes`. Check order: buffer range, then
  timeout, then the path contract. A block error is the result, and the file
  closes with `OP_CLOSE` first; every path that opened the file passes CLOSE
  before END.
- `Lazy.write_lines` writes through `agc_line_writer`: each line and its LF go
  into a handle buffer of `CHUNK` (64 KiB, not `WRITE_BUFFER`), a full buffer
  going out as one `OP_WRITE`. A line over `LIMIT` is an error. The handle is
  private, so no handle lock is taken.

## Input (`vm/input.c`)

- The only stdin reader. Statuses are OK, EOF, WAIT and FAILED. One growing
  runtime buffer serves `gets`, `read`, `read_bytes` and `eof?`. An EOF read
  bumps `eof_seq`, and each task sees it once (`input_seen`). A `scanned` offset
  keeps line search linear.
- Linux: a pipe, FIFO, terminal or socket stdin is read on the loop
  (`watch_stdin`). A pipe or terminal is reopened through `/proc/self/fd/N` with
  `O_NONBLOCK`, so the inherited description keeps its flags; a socket uses
  `MSG_DONTWAIT`. A stdin that cannot be reopened (EACCES, no `/proc`) is polled
  through a duplicate (`poll_blocking`): the poll ends with `READ_READY`, and
  the next read is a pool job of at most `FIONREAD` bytes, started only if a
  poll with no wait still sees input (`input_there`, on the scheduler and again
  in `read_work`; no input or `EAGAIN` is `READ_AGAIN`, back to the poll). Other
  stdin is read by one pool job. Its `done` half appends the bytes and wakes the
  readers, which re-run (retry). A cancel of the task that started a read on the
  loop stops the poll (the poll kind's `cancel` half) and ends the job with no
  bytes (`READ_CANCELLED`), so a later byte stays for the next reader; a pool
  read (a regular file) stays in flight. The half returns false and calls
  `agc_io_ready`, so the job ends through `done`, not `drop`.
- Windows reads every stdin kind, console included, with one blocking `_read` on
  a reader thread of its own (`agc_stdin_*` in `vm/stdio_windows.c`), never in
  the pool. It is an `external` job that an async handle ends; its `cancel`
  half stops the read (`agc_stdin_cancel`: an Enter key put in a console line
  read, a stop event for a raw-mode wait, `CancelSynchronousIo` for a pipe), and
  the end of the run does not wait for it (§14.1).
- Only `vm/input.c` reads fd 0. `agc_vm_init` leaves input closed (`fd = -1`,
  always EOF) and `System.args` empty; `agc_launch_vm` opens fd 0 (not for the
  front end) and fills the args, so C tests and the fuzzer never block on stdin.
  The driver copies a non-file stdin into the VM with a thread it kills when the
  VM exits.
- Every lossy decode (stdin, arguments, `System.env`, process output,
  `C.String`, error texts) is `agc_utf8_decode`: one replacement per maximal
  invalid subsequence, as `bytes.scrub` and Python's `"replace"`. Stdin gets
  U+FFFD, arguments `?`.

## Output (`vm/output.c`)

Design (the ring, the FIFO of writers, the write modes per system, one target
with one buffer, the notice modes): `docs/vm/10-io-scheduler.md` §10.2.2,
"stdout and stderr".

- The only writer of stdout and stderr: `agc_write`, `agc_output_waiting`,
  `agc_drain` (for `IO.flush`) and `agc_flush`. `output.c` has no OS branch:
  `vm/stdio_posix.c` and `vm/stdio_windows.c` pick `agc_write_mode`.
- `agc_output_forward` (a child's stderr, on the I/O thread) uses only the
  `spare` room and waits past `AGC_FORWARD_BOUND`; a failure that lost only
  forwarded bytes does not fail the run.
- `agc_output_busy` keeps `flushing()` waiting while a buffer holds data.
- VM notices go through `agc_notice_begin` and `agc_notice_end`
  (`AGC_NOTICE_QUEUED`, `AGC_NOTICE_KEPT`, `AGC_NOTICE_FINAL`).

## Gotchas

- Never `fwrite` to `vm->rt->out.file` or `err.file` from builtin code. Use
  `agc_write`, which parks the task and runs the builtin again. So the builtin
  works out its text first (passing none when `agc_output_waiting` says it
  already waits) and touches no state the second run would repeat. `agc_vm_init`
  leaves both streams on the blocking `FILE *` it was given (`base` is null), so
  C tests and the fuzzer never depend on the loop. `vm/process.c` hands a
  child's stderr to `agc_output_forward` and stops reading the pipe while that
  queue is full; for a stream on its `FILE` (`agc_output_on_file`) a pool
  thread writes the chunk instead, since the I/O thread never calls `fwrite`.
- A builtin whose work grows with its input sets a turn cost
  (`docs/vm/10-io-scheduler.md` §10.2.1), taken from the turn only, never from
  `steps_left`, so `--max-steps` stops a program at the same place.
- No new mutable `static` or global in `vm/` (rule and exceptions:
  `references/vm-c.md`). State goes in the runtime, scheduler or task struct;
  lazy init uses `pthread_once` or runs at start-up.

## Native Windows files

- `files.c` shares validation, buffers, task ownership and pool deadlines with
  Unix. Do not put `uv.h` or Win32 headers in the driver to reach these
  operations. Regular files use binary descriptors and UTF-8 paths;
  `Path.resolve` keeps drive and UNC roots.
- Windows locks use non-blocking `LockFileEx` over the whole file, so other
  handles cannot read or write the locked range either (unlike advisory
  `flock`). `file_state.locked` makes repeat calls on the same handle succeed.
  Only `ERROR_LOCK_VIOLATION` becomes `EAGAIN`.
  `File.open(..., "append")` opens with read access too (`AGC_FS_LOCKABLE`),
  since `LockFileEx` refuses a handle with only `FILE_APPEND_DATA`.
- Windows `Path.remove` traverses by handle with no-follow, and validates the
  raw path before normalizing it. The parents it holds share reads and writes (a
  rename into them needs it), never deletes, so they cannot be moved. An empty
  one can still become a link, so each entry is opened with `OBJ_DONT_REPARSE`
  and must have its path in the held parent (`remove_opened_in`).
  Destructive tests need the scratch harness.
- A private handoff checks the owner, DACL, regular type and single link on the
  opened handle before it marks that handle for deletion; a failed check
  preserves the file (`docs/vm/08-loader-and-cli.md`). The native handoff
  deletion tests run only when `CI` is set, in test-owned directories.
- Filesystem adapter files and headers go in the lists of
  `vm/tools/check-layers.sh`; run `make vm-layers` before pushing a change to
  these boundaries.
- `System.env` lookup (`vm/system.c`) keeps empty values, rejects NUL and `=`,
  and hides the private channel marker (case-insensitively on Windows).
