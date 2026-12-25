# Processes

`Process` is an opaque handle with no constructor, fields, equality or JSON
encoding.

```text
Process.Options(timeout_ms: Int = 30000, chdir: String = ".", env: Map[String, String] = {},
                out: String = "", err: String = "", pgroup: Bool = false, pty: Bool = false)
Process.spawn(command: String, args: List[String],
              options: Process.Options = Process.Options()) -> Result[Process]
Process.send(process: Process, text: String, timeout_ms: Int) -> Result[Void]
Process.send_bytes(process: Process, bytes: Bytes, timeout_ms: Int) -> Result[Void]
Process.read_line(process: Process, timeout_ms: Int) -> Result[String]
Process.poll_line(process: Process, timeout_ms: Int) -> Result[String]
Process.read_bytes(process: Process, count: Int, timeout_ms: Int) -> Result[Bytes]
Process.close_stdin(process: Process, timeout_ms: Int) -> Result[Void]
Process.wait(process: Process, timeout_ms: Int) -> Result[Int]
Process.close(process: Process) -> Void
Process.spawn_captured(command: String, args: List[String],
                       options: Process.Options = Process.Options()) -> Result[Process]
Process.output(process: Process, timeout_ms: Int) -> Result[Process.Output]
Process.spawn_channel(command: String, args: List[String],
                      options: Process.Options = Process.Options()) -> Result[Process]
Process.channel_read_line(process: Process, timeout_ms: Int) -> Result[String]
Process.channel_send(process: Process, text: String, timeout_ms: Int) -> Result[Void]
Process.channel_close(process: Process, timeout_ms: Int) -> Result[Void]
Process.read_available(process: Process, timeout_ms: Int) -> Result[String]
Process.parent_read_line(timeout_ms: Int) -> Result[String]
Process.parent_send(text: String, timeout_ms: Int) -> Result[Void]
Process.resize(process: Process, rows: Int, cols: Int) -> Result[Void]
```

- The options of a start go in the builtin record `Process.Options`; give only
  the fields you need:
  `Process.spawn("make", [], Process.Options(chdir: "build"))`. A positional
  timeout or folder is `CHECK-TYPE-MISMATCH`, and four or more arguments are
  `CHECK-ARITY`.
- Launching needs no flag. With `--deny-run` (or `--sandbox`) every start
  returns an error beginning `denied: --deny-run`, and extern blocks are
  refused as with `--deny-native`. `agentica test` passes the `--deny-*` flags
  and `--sandbox` on to test files, step programs and programs under test.
- Each spawn starts the child in `chdir` (`"."` keeps the working directory;
  not a directory is "directory is unavailable"). The command still resolves
  against the program's working directory, not `chdir`.
- A bare command name (no `/`) is looked up in each `PATH` entry in order; the
  working directory is never added: run a program
  in the current directory as `./name`. A command with `/` is a path,
  relative to the inherited working directory unless absolute. Not found, or a
  directory, is "executable is unavailable". Children inherit the
  environment; `env` adds or replaces variables for that child only (an error
  for an empty name, `=` or NUL in a name, NUL in a value, or
  `AGENTICA_CHANNEL`, `AGENTICA_VM_METRICS[_FILE]`, `UV_USE_IO_URING`).
  Arguments go directly, with no shell interpolation. Empty commands, NUL in an
  argument and unavailable executables fail with an error Result.
- Windows runs only `.exe` and `.com` programs (`.bat` and `.cmd` never run:
  start `cmd.exe` by name for a shell). A command with `\`, `/` or a drive is
  a path, not searched in `PATH`. A bare name tries `.exe` before `.com`.
- A signal (`SIGINT`, `SIGTERM`, `SIGHUP`, `SIGUSR1`, `SIGUSR2`) that the
  program has not subscribed to (below), to the VM or to `agentica`, kills its
  running children, then writes open files, before it ends by that signal;
  `SIGQUIT` does the same and exits with 131. A second signal ends it at once,
  never before the children are stopped.
- Timeouts are positive milliseconds, including lock wait. Read and write locks
  are independent. A timeout after starting stream I/O kills and closes the
  child; timing out while waiting for its lock preserves it. Waiting for exit
  times out without terminating the child.
- Sends accept at most 1 MiB (UTF-8 text or a `Bytes`) and flush before
  succeeding. `read_bytes` accepts 0..1048576 and waits for that count or EOF:
  a short or empty EOF read succeeds.
- `read_line` takes a line of at most 1 MiB, strips LF/CRLF and decodes strict
  UTF-8. An unterminated final line succeeds; empty EOF is an error; an
  oversized line closes the child.
- `poll_line` is `read_line` whose timeout keeps the child and any part of a
  line: the error has kind `process.timeout` (end of output: `process.eof`), so
  a loop can poll the child between other work.
- A read (`read_line`, `read_bytes`, `poll_line`, `channel_read_line`) whose
  task is cancelled takes nothing: later output goes to the next read.
- `close_stdin` flushes and closes input, idempotently; later sends fail. `wait`
  returns the host exit code (nonzero too), can be repeated, preserves unread
  stdout and waits until what the child wrote to stderr is forwarded, not for
  other programs that hold its streams.
- Stderr streams separately to the program's stderr. A child can block when
  stdout's pipe fills: read in a task concurrently with sending or waiting.
- `out` and `err` (not empty) send the child's stdout and stderr to files, with
  no shell and no 1 MiB limit: created or truncated (Unix mode 0666 less the
  umask; an existing file keeps its mode), relative to the working directory.
  One file for both is shared, as `> f 2>&1`. That stream is then not readable
  (`read_line` gives the end at once) or forwarded. A folder, the VM's own
  stdout/stderr descriptor name, an internal pipe or a Windows `\\.\` or
  `\\?\` path is `error("process: out does not refer to a regular file")` (or
  `err`); another failure is an error
  starting `process: cannot open the out file`; both start nothing. NUL is an
  error; `--deny-fs` refuses them. A start that fails after the open (a file
  that cannot run) may leave the files created or truncated.
- A process belongs to the task that opened it: when that task ends (return,
  crash, cancel) the child is closed as by `close`, without waiting, unless
  `Task.spawn_owning` handed it over (`tasks.md`). `close` force-kills a running
  child, waits for it to exit (other tasks run meanwhile), closes owned
  ports/workers and is idempotent; a timeout closes the child without waiting;
  other operations on a closed handle fail. The end of the run also cleans up
  directly spawned children; descendant trees are outside the guarantee
  unless the child started with `pgroup: true` (a field of `Process.Options`):
  then it leads its own process group (a new session on POSIX: no controlling
  terminal, so no `/dev/tty` prompt, and a SIGKILLed VM leaves the group) and a
  stop while it runs signals the whole group, with SIGKILL after a SIGTERM's
  grace even if the child already exited. Descendants of a child that exited on
  its own are not stopped. Windows ignores `pgroup`.
- Operational failures return String error Results; explicit cleanup failures
  are `RUNTIME-PROCESS-CLOSE`, at the call span.
- `pty: true` (`Process.spawn` only, without `out`/`err`; Linux and macOS)
  runs the child on a pseudo-terminal, 24x80: its stdin, stdout, stderr
  (merged) and controlling terminal, so password prompts, REPLs and TUIs work.
  Output is kept as for `spawn_captured` (`read_available` works) and a stop
  signals its group. The terminal echoes what you send (not with echo off) and
  ends lines with CRLF (`read_line` strips it); read a prompt with `read_bytes`
  or `read_available`. Ctrl-C is `"\x03"`, Ctrl-D `"\x04"`. Pass `TERM` in
  `env` if needed. `Process.resize(p, rows, cols)` sends it `SIGWINCH`.

## Captured processes

`spawn_captured` works like `spawn` (same lookup, `--deny-run`, environment and
cleanup) with these differences.

- `out` and `err` are an error: the streams go to the buffers below.
- The VM reads the child's stdout and stderr all the time, so the child never
  blocks on a full pipe: stdout goes into a buffer that `read_line` and
  `read_bytes` read, stderr into its own buffer and never to the program's
  stderr. Past 1 MiB of unread stdout, or of stderr, that stream is marked
  truncated and more bytes are dropped. Once either stream is truncated, every
  stdout read returns `error("process: output exceeds 1048576 bytes")`.
- `output` waits until the child has ended and its stdout and stderr are closed,
  then returns the builtin record `Process.Output(stdout: String, stderr:
  String, truncated: Bool, status: Optional[Int], closed: Bool)`: the stdout not
  read yet, all of stderr (invalid UTF-8 becomes U+FFFD), whether either stream
  was truncated, the exit code, and whether both streams had ended. It consumes
  nothing and can repeat. A child that closed both streams and runs on gives its
  output at the timeout, with `status` `none`; one that ended while a program
  it started holds the streams gives what came, with `closed` false (check it
  when you need all the output); another timeout is
  `error("process: operation timed out")` and keeps the child. A `spawn` process
  gives `error("process: output is not captured")`.
- Closing a captured child (`close`, a stream timeout, the end of the run) sends
  `SIGTERM`, then `SIGKILL` after one second, so a child that is an Agentica
  program can stop its own children first. `close` and a timeout never wait.
  Children from `spawn` are killed at once, and on Windows every stop is
  immediate.

## Channels

Linux, macOS and Windows. `spawn_channel` works like `spawn_captured` and
also opens a channel, separate from the child's stdin, stdout and stderr, that
carries text lines both ways: a pipe per direction. The child reads descriptor
3, writes descriptor 4, and finds `AGENTICA_CHANNEL=3,4`. `spawn` and
`spawn_captured` remove that variable from the child's environment even if your
program inherited it.

- `channel_read_line` reads like `read_line` (at most 1 MiB, LF or CRLF removed,
  strict UTF-8, `error("process: end of input")` at the end; unlike `read_line`, a
  last line cut off with no LF is `error("process: line cut off")`). `channel_send`
  sends at most 1048576 bytes as they are (add your own `"\n"`).
  `channel_close` closes only the sending side, so the child reads the end of
  its input while you can still read; it is idempotent, also after the child
  exited.
- Once stdout or stderr was cut (over 1 MiB unread), a `channel_read_line` with
  no complete line returns `error("process: output exceeds 1048576 bytes")` at
  once and leaves the channel open: a later call finds the lines that come
  after. A timeout in `channel_read_line` or
  `channel_send` closes the channel, not the process (later channel calls
  return `error("process: channel is closed")`). On a child from `spawn` or
  `spawn_captured` the channel calls return `error("process: the child has no
  channel")`.
- `read_available` gives the stdout captured since the last call and consumes
  it. It never waits for more output. Output the child wrote before a channel
  line is in it once you have read that line, so a child that flushes before
  it sends gets its output attributed to that record. One call takes about
  2 MiB at most. After a truncation it returns `error("process: output exceeds
  1048576 bytes")`; on a `spawn` handle `error("process: output is not
  captured")`.
- The child's side: `Process.parent_read_line(timeout_ms)` and
  `Process.parent_send(text, timeout_ms)` use the channel the parent opened,
  with the same rules and errors; with no channel they return `error("process:
  no parent channel")`. A timeout closes the channel for good. The VM takes the
  channel at startup only when `AGENTICA_CHANNEL` is `3,4` with descriptor 3
  open for reading and 4 for writing (on Linux and macOS also `3` with one
  socket or FIFO open both ways), then hides it, so your own
  children never inherit it. These calls are for runner code:
  under `agentica test`, `Test.run` and the BDD step programs use the channel
  (`testing.md`), and a test or step calling them can break the protocol.

## Standard streams and the environment

```text
IO.read_bytes(count: Int) -> Result[Bytes]       # count 0..1048576
IO.flush() -> Void                               # stdout only
System.env(name: String) -> Result[String]       # error if unset or the name is empty, has = or NUL; ok("") if set empty
System.executable() -> String                    # absolute path of the running agentica binary ("" if unknown)
System.hostname() -> Result[String]             # the machine's host name, no flag needed (an io error if unreadable)
System.os() -> String                            # "linux", "macos", "windows", else the lowercase uname name ("unknown" if none or not printable ASCII)
System.pid() -> Int                              # the process id of this program (VM only)
System.program_name() -> String                  # the main .agc or .agcb as given ($PROGRAM_NAME)
Process.pid(process: Process) -> Result[Int]     # the child's OS pid; error once it exited (process.failed)
```

- `IO.read_bytes` waits for `count` bytes or end of input. A short final read
  succeeds; end of input before any byte, or a zero count, gives empty bytes.
  Invalid counts return an error without consuming input. Read larger streams in
  several calls. `String.from_bytes` decodes complete UTF-8 sequences only
  (`binary.md`).
- `IO.flush` flushes stdout, not stderr. A print is copied into a 64 KiB buffer
  per stream and written as the reader takes it, so output reaches a pipe
  without `IO.flush`, which can wait for a slow reader. For stdio protocols,
  write one compact JSON message per line, flush after each response and send
  logs to `IO.warn`.
- `System.env` needs no flag; `--deny-env` makes it an error starting `denied:
  --deny-env` (`System.executable`, `System.hostname`, `System.os` and
  `System.pid` stay on). The home directory is `System.env("HOME")`. No call
  lists the variables.
- `System.pid` needs no flag. Pass it to a VM you start with `--driver-pid`:
  that VM checks that its parent is this process.
- `System.program_name` is the path as typed (`app/tool.agc`, or the `.agcb`
  of `agentica run --`), not in `System.args`; `Path.real` makes it full.
- `Process.pid` of an exited (reaped) child is `process.failed`, of a closed
  one `process.closed`: the number may belong to another process by then.

## Signals

```text
System.subscribe(signals: List[System.Signal]) -> Result[Channel[System.Signal]]
System.signal_number(signal: System.Signal) -> Int   # Term 15, Int 2, Hup 1, Winch 28, Quit 3, Kill 9
Process.signal(process: Process, signal: System.Signal) -> Result[Void]
Process.signal_group(process: Process, signal: System.Signal) -> Result[Void]
Process.spawn_group(command: String, args: List[String], dir: String = ".", timeout_ms: Int = 30000) -> Result[Process]
System.signal(pid: Int, signal: System.Signal, comm: String) -> Result[Void]
```

- `System.Signal` is `Term`, `Int`, `Hup`, `Usr1`, `Usr2`, `Winch`, `Quit`,
  `Kill`. `Winch` is a terminal resize (below); it never stops the program. A
  subscribed signal arrives as a value on the channel and does not stop the
  program; exit with `128 + System.signal_number(sig)` after the cleanup.
- One pending value per signal: a burst gives one value. Every subscription
  to a signal gets it. The calling task owns the channel: its end or
  `ch.close` ends the subscription, and the signal stops the program again.
- `Quit` or `Kill` in the list is `RUNTIME-INVALID-SIGNAL`; `Quit` (`Ctrl-\`)
  stays the force stop (exit 131). An empty list is an `argument` error; a
  signal ignored at start (`nohup`, `Int` in a background shell job) stays
  ignored and the rest are subscribed, and a list of only such signals is a
  `system.signal` error; on Windows any signal but `Winch` is a
  `system.signal` error. `send` on the channel is an `argument` error. No flag
  needed, also under `--sandbox`.
- `Process.signal` signals a running child; `signal_group` its group (a
  `spawn_group` or `pgroup: true` child). An exited or closed child is an
  error; neither waits, so follow with `Process.wait` and a deadline. Windows
  returns `system.signal` errors.
- `spawn_group` starts the child in a new session with the program's stdin,
  stdout and stderr: its stream calls are `process.failed` errors, and close
  and the end of the run `SIGKILL` the whole group. The child has no
  controlling terminal (`/dev/tty` fails: no `ssh` password prompt, `less`,
  `sudo`, editor) and shares stdin with the program (a pending `IO.gets` splits
  the input); flush your output before spawning. `--deny-run` refuses it.
- As PID 1 of a container the VM reaps only the programs it started, so a
  grandchild that outlives its parent stays a zombie. Run the container with
  `docker run --init` (Compose: `init: true`); the VM has no `waitpid` reaper.
- `System.signal` reaches a process that is not a child, only while
  `/proc/<pid>/comm` (at most 15 bytes) equals `comm`, through a pidfd, so a
  reused pid is never hit. Linux 5.3+; elsewhere `signal: pidfd is
  unavailable`. `--deny-run` refuses it.

```agentica
def main() -> Void
  signals = System.subscribe([System.Signal.Term, System.Signal.Int]).unwrap!
  sig = signals.recv(3600000).unwrap!
  IO.warn("stopping on #{sig}")
  System.exit(128 + System.signal_number(sig))
end
```

## Terminal

```text
Terminal.tty?(stream: Terminal.Stream) -> Bool       # Stdin, Stdout, Stderr
Terminal.raw(on: Bool = true) -> Result[Void]        # stdin's terminal
Terminal.size() -> Result[Terminal.Size]             # rows, cols of stdout's (else stderr's)
```

- Raw mode: no echo, keys at once, Ctrl-C is the byte 3; `"\n"` still starts
  a line. Read keys with `IO.read_bytes(1)` and parse the VT sequences
  yourself. `raw(on: false)` gives the old mode back; the VM also does at
  exit, on a runtime error and on a stop signal. Windows 10+ the same (VT in
  and out).
- Not a terminal (a pipe, a file): `raw` and `size` are `io.failed` errors.
- Resize: `System.subscribe([System.Signal.Winch])`, then `Terminal.size` on
  each value; works on Windows too.

## Running code held as text (`std/code`)

`import Code from "std/code"`, for a tool that runs code it is given:

- `Code.check(source)` -> `Result[Void]` runs nothing; its error has kind
  `code.check`, and `details` with `code`, `file`, `line` and `column`.
- `Code.run(source, timeout_ms: 10_000, max_heap: 268_435_456, max_output:
  1_048_576, allow: [])` -> `Result[Code.Outcome]` runs a program with a `main`
  in a process of its own. `Outcome` has `output` (stdout, then stderr),
  `status` and `problem: Optional[Code.Problem]` (`code`, `message`,
  `position: Optional[Code.Position]`).
- A failure of the code is in `problem`, with what it printed; `error` means it
  could not be started. `status` is -1 when a limit of time or output stopped
  it. A crash that `problem` does not tell is a JSON line in `output`. Limits:
  `RUNTIME-TIME-LIMIT`, `RUNTIME-HEAP-LIMIT`, `RUNTIME-OUTPUT-LIMIT`;
  `RUNTIME-KILLED` when the system stopped it (status 137, 139 or 134).
- `s = try Code.open()` (the options of `run`; `timeout_ms` and `max_output` for
  each entry) starts a session, `Code.enter(s, text)` -> `Result[Code.Entry]`
  runs declarations or statements in it and keeps its names, and
  `Code.close(s)` ends it, as does the end of the task that opened it. `Entry`
  has `value` and `type` (`Optional[String]`, `none` without a value), `output`
  and `problem`. The session goes on after a problem of the check or a crash; a
  limit or a `System.exit` ends it, and then `enter` is an error of kind
  `code.closed`. An entry that another task's `System.exit` cut has the problem
  `RUNTIME-TASK-CANCELLED`.
- `allow` takes `Code.Access.Files`, `Net`, `Run` and `Env`; native code never
  runs. It is not a container, and `max_heap` leaves out native buffers
  (`OpenSSL.KDF.scrypt`) and the compile: run hostile code inside a container
  with a memory limit as well.
