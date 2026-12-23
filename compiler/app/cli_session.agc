## `agentica --guest MS session`, which only Code.open of std/code starts: the entries of a session come on the parent
## channel, each as JSON lists of one piece of its text, a line each, and an empty line. Each is compiled over the
## session (session/session.agc) and runs in the child of the session (session_child.agc). That child never has this
## channel, so no code of an entry can write an answer; its output goes to the standard output of this process, whole
## before the answer. The end of the channel, or of this process, ends the child, also while an entry compiles or runs.

import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Overlay from "../modules/overlay"
import Session from "../session/session"
import SourceFile from "../syntax/source_file"
import Guest from "cli_guest"
import Options from "cli_options"
import Child from "session_child"

## Serves the session until its channel or its child ends.
def run(settings: Env.Settings, options: Options.Options) -> Int
  entries: Channel[String] = Channel.new(1)
  Task.spawn(-> { listen(entries) })
  workspace = Guest.unlinked(settings.workspace, [FILE, "#{FILE} serve"])
  empty = Overlay.buffer(workspace, settings.env.windows, FILE, SourceFile.Read.Text(""))
  ready = settings.with(workspace: Guest.reachable(workspace, options.deny, [empty]))
  case started(ready, options)
    error(e) ->
      IO.warn(e.message)
      1
    ok(first) ->
      _ = Process.parent_send("ready\n", Child.WAIT)
      serve(first, entries)
  end
end

private

# The virtual file of the session. No import can name it: the file of an import ends in .agc.
FILE = "(code)"
# The most bytes of a line of the channel, less its end.
LINE_MOST = 1_048_575
LF = 10
CR = 13

struct State
  session: Session.Session
  child: Process
  settings: Env.Settings
  folder: String
  # The entries so far.
  count: Int = 0
end

# The answers as std/code reads them (Reply, Gone) and std/internal/code_host (Ending).
struct Answer
  value: Optional[String] = none
  type: Optional[String] = none
  ending: Optional[Ending] = none
  over: Bool = false
  gone: Optional[Gone] = none
end

struct Ending
  code: String
  message: String
  file: String
  line: Int
  column: Int
end

struct Gone
  status: Int
  ran: Bool = true
  exited: Bool = false
end

struct Served
  state: State
  answer: Answer
end

# The entries of the parent, whole. This task ends the process when the parent is gone, whatever the rest does.
def listen(entries: Channel[String]) -> Void
  pieces: List[String] = []
  while true
    case Process.parent_read_line(Child.WAIT)
      ok("") ->
        _ = entries.send(pieces.join(""), Child.WAIT)
        pieces = []
      ok(line) -> pieces = pieces.concat(JSON.decode(line, List[String]).unwrap_or([]))
      error(_) -> System.exit(0)
    end
  end
end

def started(settings: Env.Settings, options: Options.Options) -> Result[State]
  case Session.start(FILE, settings)
    Session.Started.Failed(problem) -> error("#{problem.code} #{problem.message}")
    Session.Started.Ready(session, bytes) ->
      flags = Child.flags(options, FILE)
      child = try Child.start(settings.self_path, flags, bytes)
      folder = Paths.directory_of(settings.workspace.real_path.call(FILE).unwrap_or(""))
      ok(State(session: session, child: child, settings: settings, folder: folder))
  end
end

def serve(first: State, entries: Channel[String]) -> Int
  state = first
  while true
    case entries.recv(Child.WAIT)
      ok(text) ->
        served = entered(state.with(count: state.count + 1), text)
        state = served.state
        _ = Process.parent_send(line_of(served.answer), Child.WAIT)
        return 0 if served.answer.gone.some?
      error(_) -> nil
    end
  end

  0
end

def line_of(answer: Answer) -> String
  line = JSON.encode(answer)
  return "#{JSON.encode(Answer(over: true))}\n" if line.bytes.size > LINE_MOST

  "#{line}\n"
end

def entered(state: State, given: String) -> Served
  text = without_last_breaks(given)

  case Session.compile(state.session, name_of(state.count), text, state.settings)
    Session.Compiled.Run(request) -> ran(state, text, request)
    Session.Compiled.Failed(problem) -> failed(state, text, ending_of(state, problem))
    Session.Compiled.Incomplete ->
      message = "the text ends inside a declaration, a statement or an expression"
      failed(state, text, Ending(code: "SESSION-INCOMPLETE", message: message, file: Guest.FILE, line: 1, column: 1))
  end
end

def without_last_breaks(text: String) -> String
  bytes = text.bytes
  kept = bytes.size
  while kept > 0 and (bytes[kept - 1] == LF or bytes[kept - 1] == CR)
    kept -= 1
  end

  text.slice(0, text.length - (bytes.size - kept))
end

# An entry that did not run.
def failed(state: State, text: String, ending: Ending) -> Served
  Served(state: state.with(session: Session.with_lines(state.session, text)), answer: Answer(ending: some(ending)))
end

def ran(state: State, text: String, request: Session.Request) -> Served
  # The code of an earlier entry may have ended the child since.
  if !Process.pid(state.child).ok?
    return Served(state: state, answer: Answer(gone: some(Gone(status: status_of(state), ran: false))))
  end

  case Child.ask(state.child, request)
    error(e) if e.is_a?("process.too_large") -> Served(state: state, answer: Answer(over: true))
    error(_) -> Served(state: state, answer: Answer(gone: some(Gone(status: status_of(state)))))
    ok(line) ->
      root = JSON.parse(line).unwrap_or(JSON.null())
      return ended(state, request, root) if Child.flag(root, "lost") or JSON.get(root, "exited").ok?
      return Served(state: state, answer: Answer(over: true)) if Child.flag(root, "over")

      after = state.with(session: Child.after(state.session, text, request, root))
      refused = Child.refusal(root)
      if refused != ""
        message = "the session refused the entry: #{refused}"
        ending = Ending(code: "SESSION-REFUSED", message: message, file: Guest.FILE, line: 1, column: 1)
        return Served(state: after, answer: Answer(ending: some(ending)))
      elsif !Child.flag(root, "ok")
        return Served(state: after, answer: Answer(ending: some(crash_of(state, request, root))))
      elsif request.shown == ""
        return Served(state: after, answer: Answer())
      end

      value = Child.text_of(root, "value")
      Served(state: after, answer: Answer(value: some(value), type: some(Guest.cut(request.shown))))
  end
end

# An entry whose answer is the end of the child. It has no problem only when its own task called System.exit.
def ended(state: State, request: Session.Request, root: JSON.Value) -> Served
  exited = JSON.get(root, "exited").ok?
  status = status_of(state)
  ending: Optional[Ending] = none
  if !exited
    ending = some(crash_of(state, request, root))
  elsif Child.flag(root, "cut")
    message = "the session ended with status #{status} before the entry did"
    ending = some(Ending(code: "RUNTIME-TASK-CANCELLED", message: message, file: "", line: 0, column: 0))
  end

  gone = Gone(status: status, ran: !Child.flag(root, "idle"), exited: exited)
  Served(state: state, answer: Answer(ending: ending, gone: some(gone)))
end

# The exit status of the child once it has ended.
def status_of(state: State) -> Int = Process.wait(state.child, Child.WAIT).unwrap_or(1)

# The name of the text of the entry `count` in the session.
def name_of(count: Int) -> String = "entry #{count}"

# A problem at `line` of `file`: the entry's own lines are of code.agc, as those of a program.
def placed(state: State, code: String, message: String, file: String, line: Int, column: Int) -> Ending
  shown = Paths.stored_name(state.folder, file)
  if file == name_of(state.count)
    shown = Guest.FILE
  end

  Ending(code: code, message: Guest.cut(message), file: shown, line: line, column: column)
end

def ending_of(state: State, problem: Problems.Problem) -> Ending
  message = problem.message
  case problem.help
    Diag.Help.Hint(text) -> message = "#{message}\nhelp: #{text}"
    Diag.Help.NoHelp -> nil
  end

  start = problem.span.start
  placed(state, problem.code, message, problem.file, start.line, start.column)
end

# The crash that the child tells, whose place in the session's file is a line of the entry that wrote it.
def crash_of(state: State, request: Session.Request, root: JSON.Value) -> Ending
  found = JSON.get(root, "diagnostic").unwrap_or(JSON.null())
  range = JSON.get(found, "range").unwrap_or(JSON.null())
  start = JSON.get(range, "start").unwrap_or(JSON.null())
  line = int_of(start, "line")
  column = int_of(start, "column")
  file = Child.text_of(found, "file")
  if Session.session_file?(state.session, file)
    for text in request.loaded.texts
      if line >= text.first and line < text.first + text.count
        return crash(state, found, text.name, line - text.first + 1, column)
      end
    end
  end

  crash(state, found, file, line, column)
end

def crash(state: State, found: JSON.Value, file: String, line: Int, column: Int) -> Ending
  placed(state, Child.text_of(found, "code"), Child.text_of(found, "message"), file, line, column)
end

def int_of(root: JSON.Value, key: String) -> Int
  found = JSON.get(root, key)
  return 0 if !found.ok?

  JSON.int(found.unwrap!).unwrap_or(0)
end
