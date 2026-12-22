## Checks and runs Agentica code that a program holds as text, such as code that a language model wrote for a tool.
##
## Import it with `import Code from "std/code"`. The code runs in a process of its own, under the `--deny-*` flags for
## what `allow` leaves out and with limits of time, memory and output. It is not a container: nothing but the runtime
## keeps the code in, so run a stranger's code inside a container as well.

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

## Why the code failed: a diagnostic of the check or of the run, or `RUNTIME-TIME-LIMIT`, `RUNTIME-HEAP-LIMIT` or
## `RUNTIME-OUTPUT-LIMIT`, which have no position.
struct Problem
  code: String
  message: String
  position: Optional[Position] = none
end

## How a run ended.
struct Outcome
  ## What the code wrote to its standard output, then what it wrote to its standard error.
  output: String
  ## Its exit status: 1 when it failed, and -1 when a limit of time or output stopped it.
  status: Int
  ## `none` when the code ended on its own, whatever its status.
  problem: Optional[Problem] = none
end

## Checks `source` as `agentica check` does, and runs nothing. A problem is an error of kind `code.check` whose
## `details` hold `code`, `file`, `line` and `column`.
def check(source: String) -> Result[Void]
  deadline = Time.monotonic_ms() + CHECK_TIMEOUT
  child = try start(["--guest", "check"], [], CHECK_TIMEOUT)
  give(child, source, deadline)
  status = Process.wait(child, left(deadline))
  written = Process.output(child, GRACE)
  Process.close(child)
  return ok() if status.unwrap_or(-1) == 0
  return error("the check took more than #{CHECK_TIMEOUT} ms", kind: "code.failed") if !status.ok?

  stderr = try written
  found = try diagnostic_of(stderr.stderr)
  details = {"code": found.code}
  case found.position
    some(at) -> details = details.put("file", at.file).put("line", "#{at.line}").put("column", "#{at.column}")
    none -> nil
  end
  error(found.message, kind: "code.check", details: details)
end

## Runs `source`, a program with a `main`, and waits for its end. `timeout_ms` covers its compile and its run,
## `max_heap` is in bytes, and `max_output`, in bytes, is at most 1048576. A failure of the code is the `problem` of
## the outcome; an error means that the code could not be started.
def run(
  source: String,
  timeout_ms: Int = 10_000,
  max_heap: Int = 268_435_456,
  max_output: Int = 1_048_576,
  allow: List[Access] = [],
) -> Result[Outcome]
  return error("timeout_ms must be positive", kind: "argument") if timeout_ms < 1
  return error("max_heap must be positive", kind: "argument") if max_heap < 1
  return error("max_output must be 1..#{OUTPUT_MOST}", kind: "argument") if max_output < 1 or max_output > OUTPUT_MOST

  deadline = Time.monotonic_ms() + timeout_ms
  child = try start(["--max-heap", "#{max_heap}", "--guest"], allow, timeout_ms)
  key = OpenSSL.Random.hex()
  hello = key
  if allow.include?(Access.Run)
    hello = "#{key} #{Host.STAY}"
  end

  _ = Process.channel_send(child, "#{hello}\n", left(deadline))
  give(child, source, deadline)
  ending = watch(child, key, deadline)
  outcome = settled(child, ending, allow, max_output)
  Process.close(child)
  outcome
end

private

CHECK_TIMEOUT = 10_000
# How long a child that was told to stop has to write its last output, in milliseconds.
GRACE = 2_000
# What Process keeps of the output of a child, and the most that one Process.send takes.
OUTPUT_MOST = 1_048_576
# The status of an outcome with no exit status of its own.
STOPPED = -1
HEAP_STATUS = 70
HEAP_CODE = "RUNTIME-HEAP-LIMIT"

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
end

struct Region
  start: Place
end

struct Place
  line: Int
  column: Int
end

# Starts the binary of this program with `words`, which read the code from the standard input. Without Access.Env, code
# that could read the environment in another way (a file of /proc, a program it starts) gets only PATH, where
# the system has `env`.
def start(words: List[String], allow: List[Access], timeout_ms: Int) -> Result[Process]
  args = ["--json", "--no-cache", "--deny-native"].concat(denied(allow)).concat(words)
  options = Process.Options(timeout_ms: timeout_ms, pgroup: true)
  binary = System.executable()
  reaches = allow.include?(Access.Files) or allow.include?(Access.Run)
  if reaches and !allow.include?(Access.Env) and System.os() != "windows"
    path = System.env("PATH").unwrap_or("")
    return Process.spawn_channel("env", ["-i", "PATH=#{path}", "AGENTICA_CHANNEL=3,4", binary].concat(args), options)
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
      error(e) if e.is_a?("process.too_large") -> return Watched(started: started, ending: Ending.Overflow)
      error(_) -> return Watched(started: started, ending: Ending.Gone)
    end
  end

  Watched(started: started, ending: Ending.Late)
end

def settled(child: Process, seen: Watched, allow: List[Access], max_output: Int) -> Result[Outcome]
  late = Problem(code: "RUNTIME-TIME-LIMIT", message: "the code ran past its time limit")
  return ok(Outcome(output: "", status: STOPPED, problem: some(late))) if !seen.started and seen.ending == Ending.Late

  stop(child, seen.ending, allow)
  written = Process.output(child, GRACE)
  status = STOPPED
  if seen.ending == Ending.Gone
    status = Process.wait(child, GRACE).unwrap_or(STOPPED)
  end

  # A program that the code left running holds the streams open: what came so far is the output.
  stdout = Process.read_available(child, GRACE).unwrap_or("")
  stderr = ""
  overflow = false
  case written
    ok(all) ->
      stdout = all.stdout
      stderr = all.stderr
      overflow = all.truncated
    error(_) -> nil
  end
  if !seen.started and seen.ending == Ending.Gone
    return ok(Outcome(output: "", status: status, problem: some(try diagnostic_of(stderr))))
  end

  lines = stderr.split("\n")
  printed = stdout + lines.select { |line| not (crash?(line) or heap?(line, status)) }.join("\n")
  output = cut(printed, max_output)
  if seen.ending == Ending.Late
    return ok(Outcome(output: output, status: STOPPED, problem: some(late)))
  elsif seen.ending == Ending.Overflow or overflow or output.length < printed.length
    problem = Problem(code: "RUNTIME-OUTPUT-LIMIT", message: "the code wrote more than #{max_output} bytes")
    return ok(Outcome(output: output, status: STOPPED, problem: some(problem)))
  end

  case seen.ending
    Ending.Said(ending) if ending.code != "" ->
      at = Position(file: ending.file, line: ending.line, column: ending.column)
      problem = Problem(code: ending.code, message: ending.message, position: some(at))
      ok(Outcome(output: output, status: 1, problem: some(problem)))
    Ending.Said(_) -> ok(Outcome(output: output, status: 0))
    _ ->
      return ok(Outcome(output: output, status: status)) if !lines.any? { |line| heap?(line, status) }

      problem = Problem(code: HEAP_CODE, message: "the code needs more memory than max_heap allows")
      ok(Outcome(output: output, status: status, problem: some(problem)))
  end
end

# Makes the child end if it has not, so that its output does. A signal reaches the programs it started too; elsewhere,
# and where there are none, the end of the channel stops it.
def stop(child: Process, ending: Ending, allow: List[Access]) -> Void
  return if ending == Ending.Gone

  if allow.include?(Access.Run)
    return if Process.signal_group(child, System.Signal.Term).ok?
  end

  _ = Process.channel_close(child, GRACE)
end

# The diagnostic of the front end in what it wrote to its standard error.
def diagnostic_of(stderr: String) -> Result[Problem]
  for line in stderr.split("\n").reverse
    case JSON.decode(line, Diagnostic)
      ok(found) -> return ok(problem_of(found))
      error(_) -> nil
    end
  end

  error("the code could not be started: #{stderr.strip}", kind: "code.failed")
end

def problem_of(found: Diagnostic) -> Problem
  message = found.message
  case found.help
    some(help) -> message = "#{message}\nhelp: #{help}"
    none -> nil
  end
  case found.range
    some(range) ->
      at = Position(file: found.file.unwrap_or(""), line: range.start.line, column: range.start.column)
      Problem(code: found.code, message: message, position: some(at))
    none -> Problem(code: found.code, message: message)
  end
end

# The line that the VM writes for a crash of a task, which the problem tells.
def crash?(line: String) -> Bool = line.start_with?("{\"code\":\"RUNTIME-") and line.strip.end_with?(",\"task\":true}")

# The line that the VM ends with when the heap is full.
def heap?(line: String, status: Int) -> Bool = status == HEAP_STATUS and line.start_with?("{\"code\":\"#{HEAP_CODE}\"")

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
