## 14. VM core invariants

The VM core is the scheduler, the loop and the runtime under them (`vm/task.c`,
`vm/loop.c`, `vm/input.c`, `vm/files.c`, `vm/process.c`, `vm/tcp.c`, and the
HTTP and TLS code on top). It must stay small enough for one person to hold in
their head. The rule is **one way for each job**. A reviewer checks every core
PR against 14.1 to 14.5 and the entry rule of 14.6. A PR that breaks one either
changes the rule here first, with the reason, or does not merge.

The mechanisms are in §10.2.1 and §10.2.2 (`10-io-scheduler.md`), §10.4
(`10-io-processes.md`), §10.7.2 (`10-io-http.md`) and the [task
rules][task-rules].

### 14.1 Waiting

**Rule.** A task waits only by parking: on a job (`agc_io_start`, the task's
`parked`), on a list the scheduler owns (a handle's lock FIFO, a task's
awaiters, the stdin waiters `rt->in.waiters`, the output waiters
`rt->out.waiters` and `rt->err.waiters`), or in its scheduler's timer heap
(`agc_task_park_until`, `vm/timers.c`), alone or next to one of those lists.
Nothing else blocks. The loop thread never blocks on a descriptor. Every wait
has an exit that `agc_task_cancel` knows (§14.3).

A blocked `read()` on a pool thread would hang the VM at exit: the exit path
joins the pool, and the pool would wait for a FIFO that never writes.

- **Regular files** (and directories) use the libuv thread pool, since a read or
  write on them ends in bounded time. A whole-file call of any size
  (`File.sha256`, `File.copy`) is a loop of such reads and writes on one pool
  thread; `File.copy` also stops between two blocks when its deadline passed or
  the run is over (`work_copy`), and `File.sha256` runs to its end. The other
  bounded pool work is DNS (`getaddrinfo`) and the TLS setup jobs that load CA,
  certificate and key files (§10.2.2, pool size).
- **Pipes, FIFOs, terminals, sockets and other character devices that can wait**
  are non-blocking on the loop (`uv_pipe_t`, `uv_tcp_t` or a poll handle,
  `agc_poller` in `vm/loop.c`), never a pool job: a pool thread that waits
  forever cannot be cancelled or joined. That covers sockets, process pipes,
  stdin, stdout and stderr, the `File` calls and the waits of
  `Native.wait_readable` and `wait_writable`, which poll a duplicate of the
  descriptor that the poller owns (`agc_poller_open_copy`): the job's timer is
  the timeout, its `cancel` half stops the poll, and its end closes the copy.
- A descriptor picks one of the two by what it is, never by how it was named.
  `vm/files.c` opens with `O_NONBLOCK`, then `fstat` (regular files, block
  devices and directories go to the pool) and an `epoll_ctl` probe. Only `EPERM`
  from the probe means "never waits" (`/dev/null`, `/dev/zero`), and those go to
  the pool and are set blocking. Any other probe error, or a poll handle that
  cannot be made, is the call's error, never a silent fall back to the pool.
- **Native compute calls** (`compute def`) run on the compute pool, VM threads
  apart from the libuv pool (§16.9, "Compute pool"). Such a call may run without
  bound and cannot be stopped once started (a cancel skips a queued one), so it
  never takes a libuv pool thread. The key derivations of `KDF` and the RSA key
  generations of `OpenSSL.PKey.generate_key` run there too, as jobs of their own
  kind (work capped before the job starts; a key generation is bounded by its
  bits, at most 16384): a cancel skips a queued one and drops the key of a
  running one. What the end of the run does
  with compute calls is in §14.4 (steps 0 and 3).
- **Native main calls** (`main def`) are compute calls that run on the main
  thread of the process (§16.9, "The main thread"). All the rules of the item
  above hold for them.

Known exceptions (the mechanisms are in §10.2.2):

- **Windows `File` calls.** `probe` and `path_string` in `vm/files.c` refuse a
  named pipe or a device (and the `\\.\`, `\\?\` and `//./` spellings) at
  once, so no `File` call waits on a stream. The waiting streams reach the VM as
  sockets, process pipes and the standard streams.
- **Windows stdin.** One blocking `_read` on a thread of the VM's own reads
  every stdin kind, and the task waits on the loop for that job; a cancelled
  reader detaches the job. A portability exception, not a pattern for other I/O
  (§10.2.2, Stdin).
- **Windows stdout and stderr.** The loop never waits for a reader: a pipe is
  written by a libuv pipe handle, a console or a refused handle by a pool job
  (§10.2.2, Windows). The stop signal and the final notices share one wait of
  up to 200 ms that the exit uses.
- **Pool-thread fallbacks.** stdin stays a pool job with a blocking read when it
  cannot be made non-blocking (§10.2.2, Stdin). A regular file whose read can
  block (`/proc/kmsg`, some `/sys` files) keeps one pool thread until the read
  returns.
- **stdout and stderr fallbacks.** A stream keeps the blocking `fwrite` of its
  `FILE *` only when the loop cannot take it: the reopen or the `dup` fails, the
  descriptor is not open for writing, it is another descriptor type, or the
  build is not Linux, macOS or Windows. A full pipe then stalls every task, the
  final `fflush` is not bounded by the flush limit, and a stop signal interrupts
  the write (`EINTR`) and ends the run (§14.4). A child's stderr goes through
  the same buffer (`agc_output_forward`); in the fallback one libuv pool write
  at a time takes the chunks of all children in turn, and a child's pipe is not
  read until its chunk is written. A stuck stderr then stops the children and
  holds one pool thread (shared with file jobs and name lookups), but not the
  I/O thread (§10.2.3, Output). That write starts the pool, so under a low
  `ulimit` a run can end there with status 70.
- **Release flush of a file handle.** When a file job is dropped before its pool
  work ran (its timeout, a cancel, or the flush limit), or a handle is released
  at the end of the run (`release_handles`), `release_state` in `vm/files.c`
  writes what the handle buffers with one blocking write on the loop thread.
  Only a regular file or a device that never waits is written so, which bounds
  the write: at most 4 KiB (`WRITE_BUFFER`) for a `File.open` handle and 64 KiB
  (`CHUNK`) for the `Lazy.write_lines` handle. The release of a `"temp"` handle
  adds a stat and an unlink of its path (`free_state`).

### 14.2 Timeouts

**Rule.** Two ways, one per kind of wait.

- **An I/O job's deadline is its job's timer.** A builtin that takes
  `timeout_ms` for work or a wait on the loop passes it to `agc_io_start`, whose
  job owns one `uv_timer_t` (`start_job` in `vm/loop.c`). When it fires, the job
  ends with the timeout error and the task wakes. The timer lives with the job
  because the START request that the job pays anyway starts it, and the job's
  outcome decides between the timeout and the completion. The loop's clock
  counts whole milliseconds. On Linux, where an exact read is a system call
  (timed once per process: a clock source with no vDSO path, such as an HPET),
  it is the coarse monotonic clock (`agc_uv_clock_getres`, `vm/clock_posix.c`);
  on other Linux hosts libuv gets `CLOCK_MONOTONIC`. `timer_length` adds the
  clock's lag, so the timeout never ends early; with the coarse clock it may end
  up to about two ticks and 2 ms late.
- **A wait with only a deadline is a task timer.** It arms the task's own timer
  in the scheduler's heap (`agc_task_park_until`, `vm/timers.c`). Such a wait
  has no I/O, so it needs no job, no registry slot and no request to the I/O
  thread. §16.9, "Timers", lists the waits that use it. The scheduler's clock
  counts whole milliseconds, rounded down, so a deadline (`agc_deadline_ms`)
  counts one millisecond more than the timeout: the wait never ends early.

No builtin starts its own timer for a timeout. A few timers are not
job timeouts and stay: a captured child's grace period (§10.4), the
end-of-run flush deadline (§14.4), the
3-second stop grace timer (`STOP_GRACE_SECONDS` in `vm/loop.c`, §10.2.2, Stop
signals), and
the end-of-run wait for the children (`await_exits` in `vm/process.c`, §14.4).
The time limit of a child of `std/code` is a thread that sleeps, not a timer: it
must fire while the loop and every scheduler are held (`--guest`,
[08-loader-and-cli.md](08-loader-and-cli.md)). A new one needs a reason here.

### 14.3 Cancelling

**Rule.** One way: `agc_task_cancel` (§10.2.1, Cancellation). It knows every
place a task can park (§14.1) and takes the task out of each one. A new kind of
wait adds its case to `agc_task_cancel` and to `vm/tests/task_cancel_test.c` in
the same PR. A crash (cancellation), `Test.run`'s leftovers and the public
`Task.cancel` cancel through it. Nothing else cancels a wait. A timer, a job's
completion and a crash also unlink a task, but they end a wait; they do not
cancel one. `unlink_task` takes a cancelled task out of every wait, its timer
included (`agc_timers_disarm`).

A task cancelled from another scheduler finishes its turn first (§10.2.3), after
the cancel walk over its descendants. A task it spawns in that turn starts
cancelled: the spawn reads the flag of the parent (or of the task that owns the
groups above it) under `rt->sync`, which the walk holds too, and ends the child
before it runs (`spawn_child` in `vm/task.c`). A handle handed to the child is
moved first, so the child's end closes it. An end hook set after the spawn
(`Task.map`'s items, `HttpWire.spawn`) may not run for such a child; its caller
is cancelled too, so nothing waits for the hook. A turn that fails with a
diagnostic that is not fatal in a task already cancelled (such as `Task.await`
of that child) ends the task as cancelled, not as a crash: a flag set during the
turn wins. A read in that last turn takes no input (`agc_read_cancelled`,
#2170): `TCP.accept`, `HttpWire.accept`, `TCP` and `HttpWire` reads, `Process`
reads of stdout and of the channel, `File.read_line` and `File.read_bytes` on a
handle (#2197), `Channel.recv` and the reads of stdin give
`error("task: cancelled")` (`gets!` and `IO.read`, which have no `Result`, stop
the task), and what was there (a line, a value, a connection) stays for the next
reader; a value a send reserved for the task goes to the next receiver. A locked
builtin reads the flag under `rt->sync`, which the cancel walk holds, so it does
not change during the read; `TCP` looks again after `recv_here`, which drops
`rt->sync` across the receive. `File.seek` is not refused: it takes no input, so
a seek in a cancelled task moves the handle for the other readers but loses no
line.

A cancelled job is detached (`agc_io_detach`). A loop job is stopped by its
`cancel` half. A wait that has taken nothing yet leaves its queue at once, on
the I/O thread: a `TCP.accept` leaves the listener's queue, and a read of a
socket, of a child's output or of a child channel leaves the reader slot
(`request_cancel` in `vm/tcp.c`, `vm/process.c` and `vm/duplex.c`), as an HTTP
server's waiter does (`waiter_cancel`). The next connection then goes to a live
accept, and the bytes stay in the input for the next read. A read that the I/O
thread served before the cancel reached it gives its line (with its ending) or
its bytes back to the front of the input, since its task never took them; every
locked read's job still holds the reader lock then, so no other read came in
between (a retry read of the parent channel takes no lock and keeps its line for
the retried call). Any other wait that has taken something keeps its result: its
`done` half runs and the result is dropped, so a served accept's socket is
closed. A pool job runs to its end, which §14.1 keeps bounded except for its
explicit stdin exceptions. A `File.read_line` or `File.read_bytes` that its
work served gives its line or bytes back to the front of the handle's buffer at
its detached end (`agc_io_start_give_back`, #2205), before the handle's lock
goes on, so the next reader gets them; a read of a FIFO does the same when its
`cancel` half drops it. A compute call that has started runs to its end too,
without bound, and its result is dropped; one still queued is skipped. A pool
job that goes on to wait on the loop (`agc_io_start_then`, a whole-file call on
a FIFO) is cancelled only in that loop phase (`cancellable` in `vm/loop.c`). A
pool kind with a `cancel` half that starts with no `more` step is
`RUNTIME-INTERNAL` when it starts (`start_job`), never later in a cancel. A task
parked in the FIFO of stdout or stderr leaves it (`agc_output_leave`, called
from `unlink_task`), and the next writer is woken if its text now fits.

A `cancel` half returns true when the job can be dropped (`drop` frees its
data). Stdin on the loop (`vm/input.c`) is the second way: its half stops the
poll, returns false and calls `agc_io_ready`, so the job ends through `done`,
which keeps the bytes of a read that ended and wakes the readers that waited.

### 14.4 Ending

**Rule.** One exit path. The file flush has a limit that is always on, 30
seconds by default, set with
`--flush-timeout MS` or the environment variable `AGENTICA_FLUSH_TIMEOUT_MS`
(the flag wins), with no way to turn it off. The owner decided this on
2026-10-13. At exit, stdout and stderr count as part of the file
flush. **When `main` ends, the program ends.** The steps are:

0. start no queued compute job any more, a main call, a KDF derivation or an RSA
   key generation included (`rt->over`, read by `run_compute` in `vm/loop.c`),
   and drop the compute calls that no pool thread has started
   (`agc_ffi_stop_queued` in `vm/ffi.c`): a call is made in full or never, one CAS on its phase decides;
1. kill child processes (`close_children`, about 2 seconds at most, driving the
   loop for their exit callbacks, §10.4 Close);
   then ask the UI toolkit's loop that is attached to the main thread, if any,
   to return (its `quit` hook, once, on a thread apart that the exit waits for
   up to the flush limit, one second at least);
2. flush stdout, stderr and open files (the file flush within the flush limit);
   the file flush includes a handle's write or close whose deadline passed
   while its pool work had not ended, since that work holds bytes the program
   wrote, and a `File.copy` in progress, which the end of the run stops at its
   next block (or before its rename) and which removes its new file;
3. free what native code still owns (`agc_ffi_end` in `vm/ffi.c`). First wait
   for the running compute calls that hold a resource or owned buffer still
   open; calls that hold nothing are not waited for. Then free every resource
   and owned buffer still open, whatever task owns it, in one pass, newest first
   (the reverse of opening). The pass stops at the first resource that a running
   call still holds (after a stop signal or at the deadline) and never skips
   past it, so an older resource that a held one points into (a database under
   its statement) never goes while C still uses the newer one. The frees run on
   a thread of their own, so a `free` that hangs holds the exit at most until
   the deadline. A resource that a held call returns during the wait is never
   freed. A stop signal ends the wait. Step 2 and this step share one deadline,
   the flush limit from the start of step 2 (`rt->flush_by`); what is not freed
   by then is left to the exit, and the warning line of the flush limit says so.
   What a `main def` made is freed on the main thread, in its place in that
   order, and frees already posted there come first. One that is posted while
   the end runs the loop is waited for too, before each batch of frees and
   before the pass ends. A main call that never returns holds the exit until the
   deadline when it holds a resource or a free waits behind it. After a stop
   signal this wait goes on only while a loop is attached, since `quit` asked it
   to return, or while no main call runs. Then the frees of the main thread are
   left to the exit, and the pass goes on with the others up to the first
   resource that one of those was made from.
   With a limit of 0 nothing is freed. A failure (the loop cannot start) prints
   the flush failure line instead. The end of `main` frees what it owns as any
   task's end does, because a `free` may write data out (`fclose`) that `_exit`
   would lose. It comes after the files so that output the program wrote first
   goes out first;
4. exit: `_exit`, and `TerminateProcess` of the process itself on Windows
   (`agc_exit_now`). A compute call may still run there and hold a lock, such
   as a C stream's, and neither runs `atexit` handlers, the C streams' flush
   or the DLLs' detach code, which could wait for it. Each final flush of the
   C streams (`agc_stdio_flush`) skips a stream whose lock another thread holds,
   so its buffered native bytes may be lost. Linux and macOS try the lock
   (`ftrylockfile`); Windows has no try-lock, so a thread of its own takes the
   lock and flushes, and the run waits at most 100 ms for it. Once a flush holds
   the lock, `fflush` can still block on the descriptor.

Nothing else is joined or drained: no task is awaited, no pool job other than
the file flush and the compute calls of step 3 is waited for, no socket is read
to its end. `System.exit` and a crash of `main` take the same path, and so does
the first stop signal (§10.2.2: SIGTERM, SIGINT, SIGHUP, SIGUSR1, SIGUSR2,
SIGQUIT). After a stop signal the flush
of stdout and stderr is one non-blocking write per stream, because a reader that
never reads would otherwise hold the stopped VM for the whole flush limit. Files
keep their wait. A second stop signal exits at once without flushing, so a stuck
flush (a FIFO nobody reads, or a test child that gets the SIGTERM of
`PR_SET_PDEATHSIG`, `agc_launch_bind` in `vm/launch.c`) need not wait for the
flush limit. A second signal that comes before the children are stopped waits
until they are, so children are never left behind, and `quit` is then not
called.

`agc_launch_settle` in `vm/launch.c` runs this path for every way the run ends
(§10.2.2, "End of run" and "Stop signals"). In UI mode it runs on the VM
thread, and `_exit` ends the main thread with the process, in or out of a main
call (§16.9, "The main thread"). `agc_io_close` serves only the
in-process harnesses and the single binary, which closes the front end's loop
before it runs the program in a new runtime. The Windows stdin reader is not
joined: a read that the close cannot cancel stays in `_read` and takes the next
input, so no later runtime in the process may read that descriptor. Children
are reaped by libuv's exit callback, never by `waitpid` or a sleep. The blocking
fallbacks of §14.1 and a successful final `fflush` on a descriptor that blocks
remain unbounded.

Known exceptions, outside the exit path: the out-of-memory and GC abort handlers
end with `_Exit(70)` and run none of these steps (§6.3), and `SIGKILL` runs none
either. Both leave children running. The time limit of a child of `std/code`
(`--guest`, [08-loader-and-cli.md](08-loader-and-cli.md)) takes the exit path
with a SIGTERM, and sends SIGKILL to the process group 3 seconds later; on
Windows it is `agc_exit_now` at once.

### 14.5 Handles

**Rule.** A handle (file, socket, listener, process, `std/http` server,
resource of native code) belongs to the task that opened it. A `Channel` has no
opener: it is unowned until `Task.spawn_owning` hands it to a task, which then
owns it like any other handle. If the owner ends, in any way (return, crash,
cancel), without closing the handle, the handle is closed. There is one close
path: `finish_task` (`vm/task.c`) ends every task and closes the handles it
still owns through `agc_close_owned`. Handing a handle to another task is
always explicit, through one hand-off form, `Task.spawn_owning` ([handle
ownership][task-rules]), which gives a handle the caller owns to the task it
spawns, in the same call. `HttpWire.spawn` (§10.7.2) is the same hand-off into
the server's task group, through the one port function `agc_task_spawn_owning`.
Ownership decides who closes a handle, not who may use it: other tasks still
use a shared handle. An `ATS` table is
exempt too: it is not an OS resource, so no task owns it.

The owner is a field of the resource (`agc_own` in `vm/loop.c`), and each task
keeps the list of the handles it owns, so a task's end costs the number of its
handles, not the size of the registry. `Task.spawn` moves nothing, and nothing
goes back to the parent when a task returns, so a handle that a helper returns
through `Task.await` is closed when the helper ends. Cancelled tasks close their
handles too (those parked in a stepper, a handler that `close_server` cancels,
the leftovers of `Test.run`, an `HttpWire.Server` whose owner is cancelled,
which frees its port). A closed handle leaves its owner's list
(`agc_unregister`). A regular file's close is a pool job that the ending task's
awaiters wait for (§10.2.1, Owners).

When the end of a task is observed (its `Task.await` returns, or `Task.map`
takes its result into a slot), the handles it owned, and those of the
descendants that its crash or cancel reached, are closed. Under `rt->sync`, a
socket, listener, process or server is marked closed; at N > 1 its close step
reaches the I/O thread before any step the observer posts. A timed-out item is
not observed this way: its slot is written at its deadline, before it or its
descendants close anything. A cancelled descendant still on a turn on another
scheduler holds the task that the cancel reached it through until that turn ends
(`hold` in `vm/task.c`, a count in `closing`). `HttpWire.server` takes the
listener off its owner's list, so ending the owner closes both, and a hand-off
moves both. `Task.spawn_owning` fails with `RUNTIME-HANDLE-NOT-OWNED` at the
handle argument when the caller does not own a handle of its argument (a struct,
enum, List, Map or Result may hold several) or it is closed, before it makes a
task and before any handle of the argument moves (all or none).

A resource of native code (`vm/ffi.c`) closes by running its C `free` once, on
`Native.close` or at its owner's end. A `compute def` call holds its resource
arguments until the call returns, and what each comes from (the resources of the
call that made it: a statement's database): a close meanwhile marks the resource
closed and takes it off its owner, and the end of the last such call runs the
`free` on a scheduler, so C never sees the pointer freed while a pool thread
uses it. A `def` call pins its resource arguments and their single parent
without `rt->sync` (`calls`: the pin adds to it and then reads `closed`, the
close sets `closed` and then reads `calls`, both sequentially consistent), and
the last unpin of a closed resource runs the `free`; a call whose resources it
cannot pin (a closed one, one that comes from two or more, or a call that makes
resources) holds them under `rt->sync` as a compute call does. A resource closed
while held holds what it comes from in turn until its free. A callback handle
(`Native.callback`) is a resource that no free function runs for: the code C
calls (the libffi closure and its data) is one per pair of a function and a
callback type, made at the first handle of the pair and never freed
(`callback_data`, listed in `agc_runtime.ffi_callbacks`), so C may call it from
any thread at any time, also after every handle is closed, with no use after
free. Each handle counts in `open` of its pair (atomic) and a close drops it at
once, held by a call or not; while `open` is 0 the code gives zero and runs
nothing (`callback_entry`). With another handle of the pair open it runs, which
is harmless: the function takes no captures and runs in the task that made the
native call. The memory is bounded by the number of distinct callback functions
and types of the program, and for hand-made bytecode by a cap of 4096 pairs,
past which `Native.callback` fails with `RUNTIME-NATIVE-CALLBACK`. The end of
the run frees what is still open (§14.4, step 3), but for the callbacks. A
resource of a native module (`resource Name` in an `extern module` block) is the
same `agc_c_resource` with the row of the module's resource table: its free is
the module's free function on its state, then `free` of the state, under the
same rules (owner, holds, pins, the end of the run). A dirty call holds its
resource arguments as a `compute def` call does, and a resource it makes is
registered when the `done` half builds the result, owned by the task that takes
it; a dropped result frees what it made, and the end of the run frees what a
finished call made for a task that never took it, before the registry. No GC
finalizer frees a resource.

A TCP socket at N > 1 has a second send path: the scheduler calls `send()`
itself, with `rt->sync` dropped and the writer lock held without a job
(`agc_handle_hold`), and only the rest goes to the I/O thread as a job that
takes the hold over; a TLS socket encrypts there first (#1188). A read that
needs bytes calls `recv()` the same way, with the reader lock held, and a TLS
socket decrypts there too (#1197). A close
during either call does not close the descriptor: the scheduler's claim
(`wstate` in `vm/tcp.c`) defers it, and the last call to end posts the close
(`direct_over`). The reason is speed, for which §14.6 lets the core change: +55%
requests per second on HTTP keep-alive at 64 connections (#1188), where every
response crossed a saturated I/O
thread. It adds no second way to wait, time out or be cancelled: a send that
does not go out at once, or a read that the kernel cannot answer, parks as a
job on the I/O thread with its timer, and a task that waits for the lock waits
in the same FIFO and is woken by the same hand-on (`agc_handle_let_go`).

A channel is the one handle made unowned. `Channel.new` makes no registry entry.
The first `Task.spawn_owning` of it (any task may do it) registers an entry with
no native object, whose close is the channel's own close (`vm/channel.c`), and
gives it to the new task. When that task ends, `agc_close_owned` runs the close,
as `Channel.close` does (parked senders wake with the closed error, readers
drain, then get it), and drops the entry. `Channel.close` from any task drops
the entry too, so an owner's later end does nothing; a closed channel cannot be
handed over. A channel owned by another task is `RUNTIME-HANDLE-NOT-OWNED` for
the caller. A channel never handed over is closed only by `Channel.close`.

### 14.6 Entry rule for the core

- No new subsystem in `vm/` without a demonstrated use case: a program that
  needs it and cannot be written well without it.
- Prefer Agentica code first (a `std/` module, then a package), then a
  separate process. C in the core is the last choice. The development skill's
  `references/library-notes.md` lists what is a builtin from day one.
- The core stays small, safe and stable: the language, the VM, the GC, the
  scheduler, tasks and channels, JSON, and the OS primitives that need the
  event loop (files, processes, timers, TCP, UDP, TLS). Everything else is an
  extension: a package written in Agentica, and a native library through the
  FFI only when it needs a library in C, C++ or Rust. The core changes for
  bugs, platforms and speed.
- Each new core concept replaces something, or justifies itself against §14.1 to
  §14.5: how it waits, times out, is cancelled, ends and owns its handles. If it
  needs a second way for any of them, it does not go in. A planned subsystem
  (VM metrics, #992) passes this rule before it starts.

[task-rules]: ../../site/content/library/concurrency/task.md
