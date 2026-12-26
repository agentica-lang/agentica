## Checks and runs Agentica code that a program holds as text, such as code that a language model wrote for a tool.
##
## Import it with `import Code from "std/code"`. The code runs in a process of its own, under the `--deny-*` flags for
## what `allow` leaves out and with limits of time, output and Agentica heap. It is not a container: nothing but the
## runtime keeps the code in, and native buffers have no limit, so run hostile code inside a container as well.

import Host from "std/internal/code_host"

## What the code may be allowed to use. Native code never is.
enum Access
  ## `File`, `Dir`, `Path`, and imports of files from the working folder.
  Files
  ## `TCP`, `UDP`, `TLS`, `DNS` and `std/http`.
  Net
  ## `Process`: the programs it starts are under no limit.
  Run
  ## `System.env`: the environment of the caller.
  Env
end

## A place in the code: `line` and `column` count from 1. `file` is `code.agc` for the code itself.
struct Position
  file: String
  line: Int
  column: Int
end

## Why the code failed: a diagnostic of the check or of the run, or `RUNTIME-TIME-LIMIT`, `RUNTIME-HEAP-LIMIT`,
## `RUNTIME-OUTPUT-LIMIT` or `RUNTIME-KILLED` (the system stopped it), which have no position.
struct Problem
  code: String
  message: String
  position: Optional[Position] = none
end

## How a run ended.
struct Outcome
  ## What the code wrote to its standard output, then what it wrote to its standard error.
  output: String
  ## Its exit status: 1 when it failed, and -1 when a limit of time or output stopped it or the status is not known.
  status: Int
  ## `none` when the code ended on its own, whatever its status.
  problem: Optional[Problem] = none
end

## What an entry of a session gave.
struct Entry
  ## What the last expression of the entry gives, as `IO.inspect` shows it, and its type. `none` for an entry that ends
  ## in a declaration, a statement or a `Void` call, and for one that failed.
  value: Optional[String] = none
  type: Optional[String] = none
  ## What the session wrote to its standard output and error since the entry before.
  output: String
  ## `none` when the entry ran to its end. In its position, `file` is `code.agc` for this entry, whose first line is 1,
  ## and `entry N` for the text of the Nth entry that the session took.
  problem: Optional[Problem] = none
end

## A session: a process that keeps the names, functions, types and imports of its entries. It belongs to the task that
## opened it and ends with it; any task can use it.
struct Session
  private

  child: Process
  inbox: Channel[Message]
  server: Task[Void]
end

## Checks `source` as `agentica check` does, and runs nothing. A problem is an error of kind `code.check` whose
## `details` hold `code`, `file`, `line` and `column`.
def check(source: String) -> Result[Void]
  deadline = Time.monotonic_ms() + CHECK_TIMEOUT
  try sized(source)
  child = try start(CHECK_TIMEOUT + GRACE, ["check"], [], CHECK_TIMEOUT)
  give(child, source, deadline)
  written = Process.output(child, left(deadline))
  status = Process.wait(child, left(deadline))
  late = stopped_by_vm?(child, deadline)
  Process.close(child)
  stderr = ""
  case written
    ok(all) -> stderr = all.stderr
    error(e) if e.is_a?("process.timeout") -> return error(CHECK_LATE, kind: "code.failed")
    error(e) -> return error(e.message, kind: e.kind)
  end
  return error(CHECK_LATE, kind: "code.failed") if late

  code = try status
  return ok() if code == 0

  found = try diagnostic_of(stderr, code)
  details = {"code": found.code}
  case found.position
    some(at) -> details = details.put("file", at.file).put("line", "#{at.line}").put("column", "#{at.column}")
    none -> nil
  end
  error(found.message, kind: "code.check", details: details)
end

## Runs `source`, a program with a `main`, and waits for its end. `timeout_ms` covers its compile and its run,
## `max_heap` is the Agentica heap in bytes (under about 32 MiB it only stops its growth), and `max_output`, in bytes,
## is at most 1048576. A failure of the code is the `problem` of the outcome; an error means that the code could not
## be started.
def run(
  source: String,
  timeout_ms: Int = 10_000,
  max_heap: Int = 268_435_456,
  max_output: Int = 1_048_576,
  allow: List[Access] = [],
) -> Result[Outcome]
  try in_range(timeout_ms, max_heap, max_output)
  try sized(source)
  deadline = Time.monotonic_ms() + timeout_ms
  child = try start(timeout_ms + GRACE, ["--max-heap", "#{max_heap}"], allow, timeout_ms)
  key = OpenSSL.Random.hex()
  hello = key
  if allow.include?(Access.Run)
    hello = "#{hello} #{Host.STAY}"
  end

  _ = Process.channel_send(child, "#{hello}\n", left(deadline))
  give(child, source, deadline)
  seen = ended(child, watch(child, key, deadline), deadline)
  if seen.ending == Ending.Gone and stopped_by_vm?(child, deadline)
    seen = seen.with(ending: Ending.Late)
  end

  outcome = settled(child, seen, max_output)
  Process.close(child)
  outcome
end

## Starts a session, with the options of `run`: `timeout_ms` and `max_output` are for each entry, and `max_heap` for
## the whole session.
def open(
  timeout_ms: Int = 10_000,
  max_heap: Int = 268_435_456,
  max_output: Int = 1_048_576,
  allow: List[Access] = [],
) -> Result[Session]
  try in_range(timeout_ms, max_heap, max_output)
  child = try start(0, ["--max-heap", "#{max_heap}", "session"], allow, START_TIMEOUT)
  if !Process.channel_read_line(child, START_TIMEOUT).ok?
    _ = Process.channel_close(child, GRACE)
    written = written_by(child, Ending.Gone, Time.monotonic_ms() + GRACE)
    Process.close(child)
    return error("the session could not be started: #{Host.short(written.stderr.strip)}", kind: "code.failed")
  end

  inbox: Channel[Message] = Channel.new(WAITING_MOST)
  opener = Task.current
  limits = Limits(timeout_ms: timeout_ms, max_output: max_output)
  server = Task.spawn(-> { serve(child, inbox, limits, opener) })
  ok(Session(child: child, inbox: inbox, server: server))
end

## Runs `text` in the session: declarations, statements, or both. Entries of several tasks run one after the other. A
## problem of the check or a crash leaves the session as it was. An entry that passes a limit, or that ends the
## process, ends the session. An error means that the entry was not run, or not to its end, with the kind
## `code.closed` when the session is closed or has ended.
def enter(session: Session, text: String) -> Result[Entry]
  try sized(text)
  answer: Channel[Result[Entry]] = Channel.new(1)
  sent = false
  while !sent
    case session.inbox.send(Message.Enter(text, answer), ALIVE_WAIT)
      ok(_) -> sent = true
      error(e) if e.is_a?("code.closed") -> return error(e)
      error(e) -> return closed(CLOSED) if !e.is_a?("channel.timeout") or !session.server.alive?
    end
  end

  while true
    alive = session.server.alive?
    case answer.recv(ALIVE_WAIT)
      ok(entry) -> return entry
      error(_) -> return closed(CLOSED) if !alive
    end
  end

  closed(CLOSED)
end

## Ends the session and the entry that runs in it. Closing twice is fine.
def close(session: Session) -> Void
  session.inbox.close
  Process.close(session.child)
  limit = Time.monotonic_ms() + GRACE
  while session.server.alive? and Time.monotonic_ms() < limit
    Task.sleep(1)
  end
end

private

CHECK_TIMEOUT = 10_000
CHECK_LATE = "the check took more than #{CHECK_TIMEOUT} ms"
# How long a session may take to start, in milliseconds.
START_TIMEOUT = 30_000
NEVER = 2_000_000_000
# How often a task that waits for an entry looks whether the session is still served, in milliseconds.
ALIVE_WAIT = 200
# The entries that can wait for their turn before `enter` waits for room.
WAITING_MOST = 1024
CLOSED = "it was closed"
# The characters of an entry in one line of the channel, which takes 1 MiB: JSON writes one in 6 bytes at most.
PIECE = 131_072
# How long a child that was told to stop has to write its last output, in milliseconds.
GRACE = 2_000
# About 11 days.
TIMEOUT_MOST = 1_000_000_000
# The most that `--max-heap` takes.
HEAP_MOST = 1_099_511_627_776
# What Process keeps of the output of a child, and the most that one Process.send takes.
OUTPUT_MOST = 1_048_576
# The most bytes that the front end reads from the standard input.
SOURCE_MOST = 16_777_216
# How long the ending of a crash may come after output that was cut, in milliseconds.
ENDING_WAIT = 500
# The status of an outcome with no exit status of its own.
STOPPED = -1
TIME_CODE = "RUNTIME-TIME-LIMIT"
HEAP_STATUS = 70
HEAP_CODE = "RUNTIME-HEAP-LIMIT"
# The status of a process that a signal ended is this and the number of the signal.
SIGNALLED = 128
# The statuses of a child that the VM ended at its own limit: SIGTERM, then SIGKILL.
LIMITED = [143, 137]
# SIGABRT, SIGKILL and SIGSEGV.
FATAL = [6, 9, 11]

# What the parent saw of the run: `started` once the code compiled, and how the run ended.
struct Watched
  started: Bool
  ending: Ending
end

enum Ending
  # The code returned or failed, as the host module said.
  Said(Host.Ending)
  # The child ended and the host module said nothing: the code did not compile, called System.exit or filled the heap.
  Gone
  Late
  Overflow
end

# A diagnostic of the front end, as `--json` writes it.
struct Diagnostic
  code: String
  message: String
  file: Optional[String]
  range: Optional[Region]
  help: Optional[String]
  task: Optional[Bool]
end

struct Limits
  timeout_ms: Int
  max_output: Int
end

enum Message
  Enter(String, Channel[Result[Entry]])
  # The task that opened the session has ended.
  Left
end

# The answer of the child to an entry (compiler/app/cli_session.agc). `over`: it is too long to send.
struct Reply
  value: Optional[String]
  type: Optional[String]
  ending: Optional[Host.Ending]
  over: Bool
  gone: Optional[Gone]
end

# How the process that runs the entries ended. `ran` is false when it had ended before the entry, and `exited` true
# after a System.exit.
struct Gone
  status: Int
  ran: Bool
  exited: Bool
end

# What `enter` gives, and why the session ended ("" while it goes on).
struct Answered
  entry: Result[Entry]
  why: String = ""
end

struct Written
  stdout: String
  stderr: String
  truncated: Bool
  status: Int
end

struct Region
  start: Place
end

struct Place
  line: Int
  column: Int
end

def in_range(timeout_ms: Int, max_heap: Int, max_output: Int) -> Result[Void]
  if timeout_ms < 1 or timeout_ms > TIMEOUT_MOST
    return error("timeout_ms must be 1..#{TIMEOUT_MOST}", kind: "argument")
  end
  return error("max_heap must be 1..#{HEAP_MOST}", kind: "argument") if max_heap < 1 or max_heap > HEAP_MOST
  return error("max_output must be 1..#{OUTPUT_MOST}", kind: "argument") if max_output < 1 or max_output > OUTPUT_MOST

  ok()
end

def sized(source: String) -> Result[Void]
  return ok() if source.bytes.size <= SOURCE_MOST

  error("the source is larger than #{SOURCE_MOST} bytes", kind: "argument")
end

# Starts the binary of this program with `words`, which read the code from the standard input. The VM ends it after
# `limit_ms` (0: never), later than this module does, for when the caller was killed. Without Access.Env, code
# that could read the environment in another way (a file of /proc, a program it starts) gets only PATH, where the
# system has `env`. `env` alone would take a binary with a `=` in its path for a variable, so `sh` starts it.
def start(limit_ms: Int, words: List[String], allow: List[Access], timeout_ms: Int) -> Result[Process]
  args = ["--guest", "#{limit_ms}", "--json", "--no-cache", "--deny-native"].concat(denied(allow)).concat(words)
  options = Process.Options(timeout_ms: timeout_ms, pgroup: true)
  binary = System.executable()
  reaches = allow.include?(Access.Files) or allow.include?(Access.Run)
  if reaches and !allow.include?(Access.Env) and System.os() != "windows"
    path = System.env("PATH").unwrap_or("")
    clean = ["-i", "PATH=#{path}", "AGENTICA_CHANNEL=3,4", "/bin/sh", "-c", "exec \"$0\" \"$@\"", binary]
    command = "env"
    if path == ""
      command = "/usr/bin/env"
    end

    return Process.spawn_channel(command, clean.concat(args), options)
  end

  Process.spawn_channel(binary, args, options)
end

def denied(allow: List[Access]) -> List[String]
  flags = {"--deny-fs": Access.Files, "--deny-net": Access.Net, "--deny-run": Access.Run, "--deny-env": Access.Env}

  flags.keys.select do |flag| not allow.include?(flags[flag]) end
end

# Gives the code to the child, and ends its input. A child that is gone shows in what follows.
def give(child: Process, source: String, deadline: Int) -> Void
  bytes = source.bytes
  at = 0
  while at < bytes.size
    size = [bytes.size - at, OUTPUT_MOST].min.unwrap_or(0)
    sent = Process.send_bytes(child, bytes.slice(at, size), left(deadline))
    return if !sent.ok?

    at += size
  end

  _ = Process.close_stdin(child, left(deadline))
end

# Reads the channel until the code ends or a limit stops it. A line without the key is the code's own.
def watch(child: Process, key: String, deadline: Int) -> Watched
  started = false
  cut_at = 0
  while Time.monotonic_ms() < deadline
    case Process.channel_read_line(child, left(deadline))
      ok(line) ->
        next if !line.start_with?("#{key} ")

        text = line.slice(key.length + 1, line.length - key.length - 1)
        if text == Host.STARTED
          started = true
          next
        end

        ending = JSON.decode(text, Host.Ending).unwrap_or(Host.Ending())
        return Watched(started: started, ending: Ending.Said(ending))
      error(e) if e.is_a?("process.timeout") -> return Watched(started: started, ending: Ending.Late)
      error(e) if e.is_a?("process.too_large") ->
        # The VM writes a crash to stderr before the host module tells it, and a long message fills stderr alone.
        now = Time.monotonic_ms()
        if cut_at == 0
          cut_at = now
        end

        return Watched(started: started, ending: Ending.Overflow) if now - cut_at >= ENDING_WAIT

        Task.sleep(10)
      # The VM closed the channel at a line of the code that is too long, and that ends the child.
      error(e) if e.is_a?("process.closed") -> return Watched(started: started, ending: Ending.Overflow)
      error(_) -> return Watched(started: started, ending: Ending.Gone)
    end
  end

  Watched(started: started, ending: Ending.Late)
end

# Waits for the end of a child whose channel ended, since the code can close the channel and go on.
def ended(child: Process, seen: Watched, deadline: Int) -> Watched
  return seen if seen.ending != Ending.Gone

  while Process.pid(child).ok?
    return seen.with(ending: Ending.Late) if Time.monotonic_ms() >= deadline

    Task.sleep(5)
  end

  seen
end

# Whether the VM ended the child at the limit that `start` gave it. This task can see that end before its own limit,
# which comes first, when something held the program past both.
def stopped_by_vm?(child: Process, deadline: Int) -> Bool
  now = Time.monotonic_ms()

  now >= deadline + GRACE and LIMITED.include?(Process.wait(child, 1).unwrap_or(STOPPED))
end

def settled(child: Process, seen: Watched, max_output: Int) -> Result[Outcome]
  late = Problem(code: TIME_CODE, message: "the code ran past its time limit")
  return ok(Outcome(output: "", status: STOPPED, problem: some(late))) if !seen.started and seen.ending == Ending.Late

  limit = Time.monotonic_ms() + GRACE
  stop(child, seen.ending, limit)
  written = written_by(child, seen.ending, limit)
  if !seen.started and seen.ending == Ending.Gone
    problem = try diagnostic_of(written.stderr, written.status)
    return ok(Outcome(output: "", status: written.status, problem: some(problem)))
  end

  lines = without_told(written.stderr.split("\n"), seen.ending)
  heap_full = seen.ending == Ending.Gone and written.status == HEAP_STATUS and heap_last?(lines)
  if heap_full
    lines = lines.take(lines.size - 2).push("")
  end

  printed = written.stdout + lines.join("\n")
  output = cut(printed, max_output)
  if seen.ending == Ending.Late
    return ok(Outcome(output: output, status: STOPPED, problem: some(late)))
  elsif seen.ending == Ending.Overflow or written.truncated or output.length < printed.length
    return ok(Outcome(output: output, status: STOPPED, problem: some(too_much(max_output))))
  end

  case seen.ending
    Ending.Said(ending) if ending.code != "" ->
      ok(Outcome(output: output, status: 1, problem: some(problem_at(ending))))
    Ending.Said(_) -> ok(Outcome(output: output, status: 0))
    _ -> ok(Outcome(output: output, status: written.status, problem: fatal(written.status, heap_full)))
  end
end

def too_much(max_output: Int) -> Problem
  Problem(code: "RUNTIME-OUTPUT-LIMIT", message: "the code wrote more than #{max_output} bytes")
end

# Why a process that said nothing ended with `status`, when a full heap or a signal ended it.
def fatal(status: Int, heap_full: Bool) -> Optional[Problem]
  return some(Problem(code: HEAP_CODE, message: "the code needs more memory than max_heap allows")) if heap_full

  signal = status - SIGNALLED
  return none if !FATAL.include?(signal)

  message = "the system stopped the code (signal #{signal}), perhaps for its memory"
  some(Problem(code: "RUNTIME-KILLED", message: message))
end

def problem_at(ending: Host.Ending) -> Problem
  return Problem(code: ending.code, message: ending.message) if ending.line == 0

  at = Position(file: ending.file, line: ending.line, column: ending.column)
  Problem(code: ending.code, message: ending.message, position: some(at))
end

# What the child wrote until `limit`, and its status when it ended by itself.
def written_by(child: Process, ending: Ending, limit: Int) -> Written
  status = STOPPED
  if ending == Ending.Gone
    status = Process.wait(child, left(limit)).unwrap_or(STOPPED)
  end

  case Process.output(child, left(limit))
    ok(all) ->
      # A crash line that fills stderr alone is no output of the code.
      truncated = all.truncated and !(cut_crash?(all.stderr, ending) and all.stdout.bytes.size < OUTPUT_MOST)
      Written(stdout: all.stdout, stderr: all.stderr, truncated: truncated, status: status)
    error(_) ->
      # The child still runs: only what came to stdout can be read.
      case Process.read_available(child, GRACE)
        ok(stdout) -> Written(stdout: stdout, stderr: "", truncated: false, status: status)
        error(e) -> Written(stdout: "", stderr: "", truncated: e.is_a?("process.too_large"), status: status)
      end
  end
end

# Makes the child end if it has not, so that its output does. The signal reaches the programs it started too; the end
# of the channel stops it where there are no signals, or when the code takes them.
def stop(child: Process, ending: Ending, limit: Int) -> Void
  return if ending == Ending.Gone

  _ = Process.signal_group(child, System.Signal.Term)
  _ = Process.channel_close(child, left(limit))
end

# The diagnostic of the front end in what it wrote to its standard error.
def diagnostic_of(stderr: String, status: Int) -> Result[Problem]
  for line in stderr.split("\n").reverse
    case JSON.decode(line, Diagnostic)
      ok(found) -> return ok(problem_of(found))
      error(_) -> nil
    end
  end

  reason = Host.short(stderr.strip)
  if reason == ""
    reason = "the compile ended with status #{status}"
  end

  error("the code could not be started: #{reason}", kind: "code.failed")
end

def problem_of(found: Diagnostic) -> Problem
  message = found.message
  case found.help
    some(help) -> message = "#{message}\nhelp: #{help}"
    none -> nil
  end
  message = Host.short(message)
  case found.range
    some(range) ->
      at = Position(file: found.file.unwrap_or(""), line: range.start.line, column: range.start.column)
      Problem(code: found.code, message: message, position: some(at))
    none -> Problem(code: found.code, message: message)
  end
end

# The lines of stderr without the one that the VM wrote for the crash that `ending` tells. A crash that it does
# not tell stays: nothing else says it.
def without_told(lines: List[String], ending: Ending) -> List[String]
  case ending
    Ending.Said(told) if told.code != "" ->
      for at in (0...lines.size).to_a.reverse
        if told?(lines[at], told) or (at == lines.size - 1 and cut_crash?(lines[at], ending))
          return lines.take(at).concat(lines.drop(at + 1))
        end
      end

      lines
    _ -> lines
  end
end

def told?(line: String, told: Host.Ending) -> Bool
  case JSON.decode(line, Diagnostic)
    ok(found) ->
      at = Position(file: told.file, line: told.line, column: told.column)
      found.task == some(true) and found.code == told.code and problem_of(found).position == some(at)
    error(_) -> false
  end
end

# Whether stderr ends in a piece of the line of the crash that `ending` tells.
def cut_crash?(stderr: String, ending: Ending) -> Bool
  case ending
    Ending.Said(told) if told.code != "" ->
      lines = stderr.split("\n")
      lines[lines.size - 1].start_with?("{\"code\":\"#{told.code}\",\"file\":")
    _ -> false
  end
end

# Whether stderr ends in the line that the VM writes when the heap is full.
def heap_last?(lines: List[String]) -> Bool
  lines.size > 1 and lines[lines.size - 1] == "" and lines[lines.size - 2].start_with?("{\"code\":\"#{HEAP_CODE}\"")
end

# The line of a full heap at the end of what a session wrote, or "". Both streams of a session are one pipe, so the
# line follows output that has no line break at its end.
def heap_line(text: String) -> String
  lines = text.split("\n")
  return "" if lines.size < 2 or lines[lines.size - 1] != ""

  head = "{\"code\":\"#{HEAP_CODE}\""
  parts = lines[lines.size - 2].split(head)
  return "" if parts.size < 2

  "#{head}#{parts[parts.size - 1]}\n"
end

# The first `most` bytes of `text`, without the piece of a character at the end.
def cut(text: String, most: Int) -> String
  bytes = text.bytes
  return text if bytes.size <= most

  kept = bytes.slice(0, most)
  case String.from_bytes(kept)
    ok(whole) -> whole
    error(e) -> String.from_bytes(kept.slice(0, e.details["byte"].to_i.unwrap_or(0))).unwrap_or("")
  end
end

def left(deadline: Int) -> Int
  remaining = deadline - Time.monotonic_ms()
  return 1 if remaining < 1

  remaining
end

def closed(why: String) -> Result[Entry] = error("the session has ended: #{why}", kind: "code.closed")

# The task of a session: it takes the entries one at a time, so an entry ends and has its answer even when the task
# that entered it is cancelled. Once the session has ended, it answers the entries that wait and ends.
def serve(child: Process, inbox: Channel[Message], limits: Limits, opener: TaskRef) -> Void
  watching = Task.monitor(opener, inbox) do |_| Message.Left end
  why = ""
  while true
    case inbox.recv(NEVER)
      ok(Message.Enter(text, answer)) ->
        entry = closed(why)
        if why == ""
          answered = unless_closed(child, entered(child, text, limits))
          entry = answered.entry
          why = answered.why
        end

        case closed(why)
          error(e) if why != "" ->
            inbox.close(e)
            Process.close(child)
          _ -> nil
        end

        _ = answer.send(entry, ALIVE_WAIT)
      ok(Message.Left) -> break
      error(e) -> break if !e.is_a?("channel.timeout")
    end
  end

  inbox.close
  Process.close(child)
  Task.demonitor(watching)
end

# What an entry gave, unless Code.close ended it: then the pieces of its answer say nothing.
def unless_closed(child: Process, answered: Answered) -> Answered
  case Process.pid(child)
    error(e) if e.is_a?("process.closed") and answered.why != "" -> Answered(entry: closed(CLOSED), why: CLOSED)
    _ -> answered
  end
end

def entered(child: Process, text: String, limits: Limits) -> Answered
  deadline = Time.monotonic_ms() + limits.timeout_ms
  # A child that is gone shows in the read that follows.
  _ = say(child, text, deadline)
  case Process.channel_read_line(child, left(deadline))
    ok(line) ->
      case JSON.decode(line, Reply)
        ok(reply) if reply.over -> stopped(child, Ending.Overflow, limits, deadline)
        ok(reply) -> replied(child, reply, limits, deadline)
        error(_) -> Answered(entry: closed("it gave a bad answer"), why: "it gave a bad answer")
      end
    error(e) if e.is_a?("process.too_large") -> stopped(child, Ending.Overflow, limits, deadline)
    error(_) if Time.monotonic_ms() >= deadline -> stopped(child, Ending.Late, limits, deadline)
    error(_) -> stopped(child, Ending.Gone, limits, deadline)
  end
end

# Sends an entry: its text in pieces, each a line of JSON, then a line that ends it.
def say(child: Process, text: String, deadline: Int) -> Result[Void]
  at = 0
  while at < text.length
    size = [text.length - at, PIECE].min.unwrap_or(0)
    try Process.channel_send(child, "#{JSON.encode([text.slice(at, size)])}\n", left(deadline))
    at += size
  end

  Process.channel_send(child, "\n", left(deadline))
end

# An entry that a limit stopped, or whose child is gone without an answer.
def stopped(child: Process, ending: Ending, limits: Limits, deadline: Int) -> Answered
  seen = ended(child, Watched(started: true, ending: ending), deadline)
  case settled(child, seen, limits.max_output)
    ok(outcome) ->
      case outcome.problem
        some(problem) -> Answered(entry: ok(Entry(output: outcome.output, problem: some(problem))), why: problem.code)
        none ->
          why = "its process ended with status #{outcome.status}: #{Host.short(outcome.output)}"
          Answered(entry: closed(why), why: why)
      end
    error(e) -> Answered(entry: closed(e.message), why: e.message)
  end
end

def replied(child: Process, reply: Reply, limits: Limits, deadline: Int) -> Answered
  case reply.gone
    some(gone) if !gone.ran ->
      why = "its code ended it with status #{gone.status}"
      return Answered(entry: closed(why), why: why)
    some(gone) -> return last_entry(child, reply.ending, gone, limits)
    none -> nil
  end

  printed = Process.read_available(child, GRACE)
  # A failed read is one that was cut at the most that Process keeps, or a closed session.
  return stopped(child, Ending.Overflow, limits, deadline) if !printed.ok?

  entry = Entry(value: reply.value, type: reply.type, output: printed.unwrap!, problem: reply.ending.map(&problem_at))
  value = reply.value.unwrap_or("")
  most = limits.max_output
  return Answered(entry: ok(entry)) if entry.output.bytes.size <= most and value.bytes.size <= most

  problem = too_much(most)
  cut_value = reply.value.map do |text| cut(text, most) end
  over = entry.with(value: cut_value, output: cut(entry.output, most), problem: some(problem))
  Answered(entry: ok(over), why: problem.code)
end

# The entry whose code ended the process that runs the entries.
def last_entry(child: Process, ending: Optional[Host.Ending], gone: Gone, limits: Limits) -> Answered
  written = written_by(child, Ending.Gone, Time.monotonic_ms() + GRACE)
  printed = written.stdout
  problem = ending.map(&problem_at)
  if !gone.exited and problem.none?
    line = ""
    if gone.status == HEAP_STATUS
      line = heap_line(printed)
    end

    printed = printed.slice(0, printed.length - line.length)
    problem = fatal(gone.status, line != "")
    if problem.none?
      message = "the process of the session ended with status #{gone.status}"
      problem = some(Problem(code: "RUNTIME-KILLED", message: message))
    end
  end

  output = cut(printed, limits.max_output)
  if written.truncated or output.length < printed.length
    problem = some(too_much(limits.max_output))
  end

  why = "its code ended it with status #{gone.status}"
  if !gone.exited
    why = problem&.code.unwrap_or(why)
  end

  Answered(entry: ok(Entry(output: output, problem: problem)), why: why)
end
