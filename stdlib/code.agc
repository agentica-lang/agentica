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

## Checks `source` as `agentica check` does, and runs nothing. A problem is an error of kind `code.check` whose
## `details` hold `code`, `file`, `line` and `column`.
def check(source: String) -> Result[Void]
  deadline = Time.monotonic_ms() + CHECK_TIMEOUT
  try sized(source)
  child = try start(["--guest", "#{CHECK_TIMEOUT + GRACE}", "check"], [], CHECK_TIMEOUT)
  give(child, source, deadline)
  written = Process.output(child, left(deadline))
  status = Process.wait(child, left(deadline))
  Process.close(child)
  stderr = ""
  case written
    ok(all) -> stderr = all.stderr
    error(e) if e.is_a?("process.timeout") ->
      return error("the check took more than #{CHECK_TIMEOUT} ms", kind: "code.failed")
    error(e) -> return error(e.message, kind: e.kind)
  end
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
  if timeout_ms < 1 or timeout_ms > TIMEOUT_MOST
    return error("timeout_ms must be 1..#{TIMEOUT_MOST}", kind: "argument")
  end
  return error("max_heap must be 1..#{HEAP_MOST}", kind: "argument") if max_heap < 1 or max_heap > HEAP_MOST
  return error("max_output must be 1..#{OUTPUT_MOST}", kind: "argument") if max_output < 1 or max_output > OUTPUT_MOST

  try sized(source)
  deadline = Time.monotonic_ms() + timeout_ms
  child = try start(["--max-heap", "#{max_heap}", "--guest", "#{timeout_ms + GRACE}"], allow, timeout_ms)
  key = OpenSSL.Random.hex()
  hello = "#{key} #{timeout_ms + GRACE}"
  if allow.include?(Access.Run)
    hello = "#{hello} #{Host.STAY}"
  end

  _ = Process.channel_send(child, "#{hello}\n", left(deadline))
  give(child, source, deadline)
  ending = ended(child, watch(child, key, deadline), deadline)
  outcome = settled(child, ending, max_output)
  Process.close(child)
  outcome
end

private

CHECK_TIMEOUT = 10_000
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
HEAP_STATUS = 70
HEAP_CODE = "RUNTIME-HEAP-LIMIT"
# The status of a process that a signal ended is this and the number of the signal.
SIGNALLED = 128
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

def sized(source: String) -> Result[Void]
  return ok() if source.bytes.size <= SOURCE_MOST

  error("the source is larger than #{SOURCE_MOST} bytes", kind: "argument")
end

# Starts the binary of this program with `words`, which read the code from the standard input. Without Access.Env, code
# that could read the environment in another way (a file of /proc, a program it starts) gets only PATH, where the
# system has `env`. `env` alone would take a binary with a `=` in its path for a variable, so `sh` starts it.
def start(words: List[String], allow: List[Access], timeout_ms: Int) -> Result[Process]
  args = ["--json", "--no-cache", "--deny-native"].concat(denied(allow)).concat(words)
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

def settled(child: Process, seen: Watched, max_output: Int) -> Result[Outcome]
  late = Problem(code: "RUNTIME-TIME-LIMIT", message: "the code ran past its time limit")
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
    problem = Problem(code: "RUNTIME-OUTPUT-LIMIT", message: "the code wrote more than #{max_output} bytes")
    return ok(Outcome(output: output, status: STOPPED, problem: some(problem)))
  elsif heap_full
    problem = Problem(code: HEAP_CODE, message: "the code needs more memory than max_heap allows")
    return ok(Outcome(output: output, status: written.status, problem: some(problem)))
  end

  case seen.ending
    Ending.Said(ending) if ending.code != "" ->
      ok(Outcome(output: output, status: 1, problem: some(problem_at(ending))))
    Ending.Said(_) -> ok(Outcome(output: output, status: 0))
    Ending.Gone if FATAL.include?(written.status - SIGNALLED) ->
      signal = written.status - SIGNALLED
      message = "the system stopped the code (signal #{signal}), perhaps for its memory"
      problem = Problem(code: "RUNTIME-KILLED", message: message)
      ok(Outcome(output: output, status: written.status, problem: some(problem)))
    _ -> ok(Outcome(output: output, status: written.status))
  end
end

def problem_at(ending: Host.Ending) -> Problem
  return Problem(code: ending.code, message: ending.message) if ending.line == 0

  at = Position(file: ending.file, line: ending.line, column: ending.column)
  Problem(code: ending.code, message: ending.message, position: some(at))
end

# What the child wrote until `limit`, and its status when it ended by itself.
def written_by(child: Process, ending: Ending, limit: Int) -> Written
  case Process.output(child, left(limit))
    ok(all) ->
      status = STOPPED
      if ending == Ending.Gone
        status = Process.wait(child, left(limit)).unwrap_or(STOPPED)
      end

      # A crash line that fills stderr alone is no output of the code.
      truncated = all.truncated and !(cut_crash?(all.stderr, ending) and all.stdout.bytes.size < OUTPUT_MOST)
      Written(stdout: all.stdout, stderr: all.stderr, truncated: truncated, status: status)
    error(_) ->
      # A program that the code left running holds the streams open: only what came to stdout can be read.
      case Process.read_available(child, GRACE)
        ok(stdout) -> Written(stdout: stdout, stderr: "", truncated: false, status: STOPPED)
        error(e) -> Written(stdout: "", stderr: "", truncated: e.is_a?("process.too_large"), status: STOPPED)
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
