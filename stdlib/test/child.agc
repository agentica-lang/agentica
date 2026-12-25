## Helpers for the child VM process of a test or a step program: its channel records and its error output.
##
## Used by `agentica test`.

import Report from "report"

## The JSON records read from a child's channel, and the message of the error that ended the reading.
struct Records
  items: List[JSON.Value]
  problem: String
end

## Reads the channel records of the child `process` until a read fails or the `deadline` passes (a `Time.monotonic_ms`
## value). Lines that are not JSON are skipped.
def read_records(process: Process, deadline: Int) -> Records
  items: List[JSON.Value] = []
  while true
    line = Process.channel_read_line(process, left(deadline))
    return Records(items: items, problem: line.message) if not line.ok?
    record = record_of(line.unwrap!)
    if not JSON.null?(record)
      items = items.push(record)
    end
  end
  Records(items: items, problem: "")
end

## Parses a channel line as JSON. Returns JSON null when it is not valid.
def record_of(line: String) -> JSON.Value = JSON.parse(line).unwrap_or(JSON.null())

## Returns the `event` text of a record, or an empty string when it is missing or not a string.
def event_of(record: JSON.Value) -> String = text_of(record, "event")

## Returns the string at `key` in a record, or an empty string when it is missing or not a string.
def text_of(record: JSON.Value, key: String) -> String
  found = JSON.get(record, key)
  return JSON.string(found.unwrap!).unwrap_or("") if found.ok?
  ""
end

## Returns the integer at `key` in a record, or 1 when it is missing or not an integer.
def int_of(record: JSON.Value, key: String) -> Int
  found = JSON.get(record, key)
  return JSON.int(found.unwrap!).unwrap_or(1) if found.ok?
  1
end

## Returns the diagnostic a crash record carries as `--json` writes it: the code, file, message, range and stack keys.
def diagnostic_of(record: JSON.Value) -> JSON.Value
  fields: Map[String, JSON.Value] = {}
  for key in ["code", "file", "message", "range", "spawned_at", "stack", "stack_omitted"]
    found = JSON.get(record, key)
    if found.ok?
      fields = fields.put(key, found.unwrap!)
    end
  end
  JSON.object(fields)
end

## Returns the string at `key` as a known detail, or an unknown one.
def detail_of(record: JSON.Value, key: String) -> Report.Detail
  found = JSON.get(record, key)
  return Report.Detail.Known(JSON.string(found.unwrap!).unwrap!) if found.ok? and JSON.string(found.unwrap!).ok?
  Report.Detail.Unknown
end

## Returns true when the error `message` says the child's channel has ended or closed.
def gone?(message: String) -> Bool
  (
    message == "process: end of input" or
    message == "process: channel is closed" or
    message.start_with?("could not write to the stream")
  )
end

## Returns true when `output` holds all that the child wrote: a program that it left behind may hold its streams.
def whole?(output: Result[Process.Output]) -> Bool = output.ok? and output.unwrap!.closed

## Returns why a child ran out of time: a program that `parent` left behind holds its output, else `late`.
def held(output: Result[Process.Output], late: String, parent: String) -> String
  return late if not output.ok? or output.unwrap!.closed
  "a program that #{parent} started still holds its output"
end

## Returns the milliseconds left until `deadline`, at most 2000.
def brief(deadline: Int) -> Int
  remaining = left(deadline)
  return remaining if remaining < 2000
  2000
end

## Returns the milliseconds left until `deadline`, at least 1.
def left(deadline: Int) -> Int
  remaining = deadline - Time.monotonic_ms()
  return 1 if remaining < 1
  remaining
end

## Builds a `Failure` for the file `path`, at line 1 and column 1.
def located(code: String, message: String, path: String) -> Report.Failure
  Report.error_at(code, message, Report.Span(file: path, line: 1, column: 1, end_column: 1))
end

## Returns `output` without one final newline.
def printed(output: String) -> String
  return output.slice(0, output.length - 1) if output.end_with?("\n")
  output
end

## Returns the last `limit` characters of `text`.
def tail(text: String, limit: Int) -> String
  return text if text.length <= limit
  text.slice(text.length - limit, limit)
end

## Reads the diagnostic a child wrote as the last line of `stderr`. A child that halts writes its `--json` diagnostic
## there, and a child with an unobserved task crash writes a summary, which becomes `RUNTIME-TASK-CRASHED`. Lines of
## task crashes are skipped. Returns an error when there is none.
def stderr_diagnostic(stderr: String, span: Report.Span) -> Result[Report.Failure]
  lines = stderr.split("\n")
    .map { |line| scenario_crash(line) }
    .filter do |line| line != "" and not vm_shape?(line, true) and not native_missing?(line) end

  return error("no diagnostic") if lines.size == 0
  last = lines[lines.size - 1]
  if summary?(last)
    summary = JSON.parse(last).unwrap!
    count = int_of(summary, "unobserved_crashes")
    first = text_of(summary, "first")
    return ok(Report.error_at("RUNTIME-TASK-CRASHED", "#{count} task crashes not observed; first: #{first}", span))
  end
  return Report.from_json(last) if vm_shape?(last, false)
  return ok(Report.error_at("RUNTIME-HEAP-LIMIT", HEAP_MESSAGE, span)) if heap_line?(last)
  error("no diagnostic")
end

## Returns the lines of `stderr` that are not diagnostics, cut to their last 65536 characters.
def stderr_text(stderr: String) -> String
  kept = stderr.split("\n").map { |line| scenario_crash(line) }.filter do |line|
    crash = vm_shape?(line, true) or vm_shape?(line, false) or heap_line?(line)
    line != "" and not (crash or summary?(line) or native_missing?(line))
  end

  tail(kept.join("\n"), 65536)
end

private

# Must stay equal to HEAP_LIMIT_TEXT in vm/value.c.
HEAP_MESSAGE = "the program needs more memory than --max-heap allows"

# Whether `line` is a crash line of the VM (vm/diag.c), field for field.
def vm_shape?(line: String, task: Bool) -> Bool
  parsed = JSON.parse(line)
  return false if not parsed.ok?
  root = parsed.unwrap!
  range = JSON.get(root, "range").unwrap_or(JSON.null())
  start = JSON.get(range, "start").unwrap_or(JSON.null())
  stop = JSON.get(range, "end").unwrap_or(JSON.null())
  fields: Map[String, JSON.Value] = {
    "code": JSON.from(text_of(root, "code")),
    "file": JSON.from(text_of(root, "file")),
    "message": JSON.from(text_of(root, "message")),
    "range": JSON.object({"start": position(start), "end": position(stop)}),
  }

  for key in ["spawned_at", "stack", "stack_omitted"]
    found = JSON.get(root, key)
    if found.ok? and trace_kind?(key, found.unwrap!)
      fields = fields.put(key, found.unwrap!)
    end
  end
  if task
    fields = fields.put("task", JSON.from(true))
  end
  Test.eq(JSON.object(fields), root).ok?
end

# The crash of the task a worker runs a scenario in (spawned in std/bdd) is that scenario's crash, as a crash of main
# is in a child of its own: the line without `task` and `spawned_at`. Any other line stays as it is.
def scenario_crash(line: String) -> String
  return line if not vm_shape?(line, true)

  root = JSON.parse(line).unwrap!
  spawned = JSON.get(root, "spawned_at").unwrap_or(JSON.null())
  return line if text_of(spawned, "file") != "std/bdd.agc"

  fields: Map[String, JSON.Value] = {}
  for key in ["code", "file", "message", "range", "stack", "stack_omitted"]
    found = JSON.get(root, key)
    if found.ok?
      fields = fields.put(key, found.unwrap!)
    end
  end
  JSON.encode(JSON.object(fields))
end

def trace_kind?(key: String, value: JSON.Value) -> Bool
  return JSON.list(value).ok? if key == "stack"
  return JSON.int(value).ok? if key == "stack_omitted"
  JSON.get(value, "file").ok?
end

def position(at: JSON.Value) -> JSON.Value
  fields: Map[String, JSON.Value] = {"line": JSON.from(int_of(at, "line")), "column": JSON.from(int_of(at, "column"))}
  JSON.object(fields)
end

# Whether `line` is the warning of the VM about a native library that a run of a .agcb did not find (vm/diag.c).
def native_missing?(line: String) -> Bool
  parsed = JSON.parse(line)
  return false if not parsed.ok?
  JSON.get(parsed.unwrap!, "native_missing").ok?
end

# The line that ends a child over --max-heap: no file or range, since it stops at an allocation.
def heap_line?(line: String) -> Bool
  fields: Map[String, JSON.Value] = {"code": JSON.from("RUNTIME-HEAP-LIMIT"), "message": JSON.from(HEAP_MESSAGE)}
  Test.eq(JSON.object(fields), JSON.parse(line).unwrap_or(JSON.null())).ok?
end

def summary?(line: String) -> Bool
  parsed = JSON.parse(line)
  return false if not parsed.ok?
  root = parsed.unwrap!
  fields: Map[String, JSON.Value] = {
    "unobserved_crashes": JSON.from(int_of(root, "unobserved_crashes")),
    "first": JSON.from(text_of(root, "first")),
  }

  Test.eq(JSON.object(fields), root).ok?
end
