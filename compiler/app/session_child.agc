## The child that runs the entries of a session, `agentica run --session -` (vm/session.c): its start, the request of
## an entry that repl/repl_session.agc compiled, and the reading of its answers.

import Repl from "../repl/repl_session"
import Options from "cli_options"
import CliRun from "cli_run"

## How long a write to the child or a wait for its answer may take, in milliseconds: an entry may run for long.
WAIT = 2_000_000_000

## The options of the child of a session whose virtual file is `file`: those of a run, without the JIT, the schedulers,
## coverage and a source root, which a session never takes.
def flags(options: Options.Options, file: String) -> List[String]
  given = CliRun.launch(options, [file], "".bytes).flags
  kept: List[String] = []
  skip = false
  for flag in given
    if skip
      skip = false
    elsif REFUSED.include?(flag)
      skip = true
    else
      kept = kept.push(flag)
    end
  end

  kept
end

## Starts the child with the first program of a session, and ends its standard input. `json` as FrontEnd.spawn_session
## takes it.
def start(binary: String, flags: List[String], json: Bool, program: Bytes) -> Result[Process]
  child = try FrontEnd.spawn_session(binary, flags, json)
  try Process.send_bytes(child, program, WAIT)
  try Process.close_stdin(child, WAIT)
  ok(child)
end

## The child's answer to the request. A child that ended before it took the request (System.exit in a task between
## entries) may have answered already: its line is read even when the request could not be sent.
def ask(child: Process, request: Repl.Request) -> Result[String]
  _ = send_request(child, request)
  Process.channel_read_line(child, WAIT)
end

def flag(root: JSON.Value, key: String) -> Bool
  found = JSON.get(root, key)
  return false if !found.ok?

  JSON.bool(found.unwrap!).unwrap_or(false)
end

def text_of(root: JSON.Value, key: String) -> String
  found = JSON.get(root, key)
  return "" if !found.ok?

  JSON.string(found.unwrap!).unwrap_or("")
end

## Why the child did not run the entry, which only a fault of the front end gives: it refused the request, or the entry
## gave back no struct of the right size.
def refusal(root: JSON.Value) -> String = "#{text_of(root, "refused")}#{text_of(root, "invalid")}"

## The session after the child's answer `root` to the entry `text`, whose request it was.
def after(session: Repl.Session, text: String, request: Repl.Request, root: JSON.Value) -> Repl.Session
  return request.ran if flag(root, "ok")
  return request.loaded if flag(root, "loaded")

  Repl.typed(session, text)
end

private

# The options that a session does not take, each with its value.
REFUSED = ["--jit", "--schedulers", "--coverage", "--source-root"]
# The hex of at most this many bytes of program goes in one `chunk` line, which the child reads up to 1 MiB.
CHUNK = 262_144

def send_request(child: Process, request: Repl.Request) -> Result[Void]
  hex = OpenSSL.Digest.hexencode(request.bytes)
  at = 0
  while at < hex.length
    size = CHUNK * 2
    if at + size > hex.length
      size = hex.length - at
    end

    try Process.channel_send(child, "chunk #{hex.slice(at, size)}\n", WAIT)
    at += size
  end

  reads = numbers(request.reads)
  writes = numbers(request.writes)
  Process.channel_send(child, "entry #{request.entry} #{reads} #{writes}\n", WAIT)
end

def numbers(slots: List[Int]) -> String
  return "-" if slots.size == 0

  slots.map { |slot: Int| slot.to_s }.join(",")
end
