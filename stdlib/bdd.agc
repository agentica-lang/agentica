## The step API of `agentica test`.
##
## A step program builds a list of steps with `step` and passes it to `run`. A handler gets the context of its scenario
## and returns it: most functions here take the context first and return it, so keep the one they return.

## The state of one scenario: the values saved with `set`, the services kept with `keep`, the current step, the
## environment and arguments for the program under test, the after hooks and the program under test.
struct Context
  ## The scenario's state.
  scenario: Scenario
end

## A step definition: a pattern and the handler that runs for the steps that match it. Build one with `step`.
struct Step
  ## The step text to match. `{string}` and `{int}` capture a value.
  pattern: String
  ## Gets the context and the captured values as strings, in order, and returns the context.
  handler: Fn[Context, List[String], Context]
end

## The feature that a scenario belongs to, as the hooks of `run` see it: its name and its own tags.
struct Feature
  ## The name after `Feature:`.
  name: String
  ## The tags written above the `Feature` line, with the `@`.
  tags: List[String]
end

## The hooks of a feature, for `run`. They run in the worker that runs the scenarios (`agentica test` keeps one
## worker per `--jobs` lane), so once for each feature and each worker, not once for each run: with the default
## `--jobs` (at most 4) a feature may start up to four times.
struct Hooks
  ## Runs before the first scenario of the feature that the worker takes, in a task that stays until `after_all`, so
  ## the handles it opens (a server program, a listener) belong to it and outlive the scenarios. What it returns is
  ## what `feature_state` gives every scenario of the feature on that worker. An error, a crash or a time out is
  ## `RUNTIME-BDD-BEFORE-ALL`: that scenario fails, and the others of the feature that need it are not executed.
  before_all: Fn[Feature, Result[JSON.Value]]
  ## Runs when the worker leaves the feature (the next scenario is of another feature, or the lane has no more),
  ## with what `before_all` returned, in the task that ran `before_all`. A worker that a failed scenario ended runs
  ## none: its handles close with it. An error or a crash is `RUNTIME-BDD-AFTER-ALL`, at the file of the feature.
  after_all: Fn[Feature, JSON.Value, Result[Void]]
end

## Returns a step that runs `handler` for the steps whose text matches `pattern`.
def step(pattern: String, handler: Fn[Context, List[String], Context]) -> Step
  Step(pattern: pattern, handler: handler)
end

## Serves the steps that `agentica test` asks for, with the built-in steps added in front of `steps`. It never returns.
## Run any other way, it prints how to run the step program and exits with code 2. `hooks` set a feature up once for
## the scenarios of a worker and take it down after them.
def run(steps: List[Step], hooks: Optional[Hooks] = none) -> Void
  all = predefined().concat(steps)
  args = System.args()
  mode = ""
  if args.size == 2 and args[0] == "--agentica-bdd"
    mode = args[1]
  end
  if mode == "list"
    check_start()
    all.each do |item|
      fields: Map[String, JSON.Value] = {"event": JSON.from("step"), "pattern": JSON.from(item.pattern)}
      deliver(record_text(fields))
    end

    emit("ready")
    System.exit(0)
  elsif mode == "scenario"
    check_start()
    single(all, hooks)
  elsif mode == "worker"
    check_start()
    work(all, hooks)
  end
  IO.warn("run this step program with agentica test --steps FILE")
  System.exit(2)
end

## Returns what `before_all` returned for the feature of this scenario, `null` when `run` has no hooks.
def feature_state(ctx: Context) -> JSON.Value = JSON.parse(ctx.scenario.settings.feature_state).unwrap_or(JSON.null())

## Returns the Doc String under the current step. Ends the scenario with an error when the step has none.
def doc_string(ctx: Context) -> String
  case ctx.scenario.step.doc
    JSON.Field.Value(text) -> text
    _ ->
      halt(ctx, "RUNTIME-BDD-CONTEXT", "this step has no Doc String")
      ""
  end
end

## Returns the Data Table under the current step as rows of cells. Ends the scenario with an error when the step has
## none.
def table(ctx: Context) -> List[List[String]]
  case ctx.scenario.step.table
    JSON.Field.Value(rows) -> rows
    _ ->
      halt(ctx, "RUNTIME-BDD-CONTEXT", "this step has no Data Table")
      []
  end
end

## Fails the scenario with `message` when `condition` is false. Returns the context.
def assert(ctx: Context, condition: Bool, message: String) -> Context
  emit("assert")
  if not condition
    halt(ctx, "RUNTIME-BDD-ASSERTION", message)
  end
  ctx
end

## Ends the scenario as skipped, with `reason` in the report. The step ends at once, like a failed assertion, and no
## later step of the scenario runs. A skipped scenario is not a failure: the run can still pass.
def skip(ctx: Context, reason: String) -> Context
  if closing?(ctx)
    halt(ctx, "RUNTIME-BDD-CONTEXT", "an after hook cannot skip the scenario")
  end
  # The hooks run first: the runner stops the child as soon as it reads the skip record.
  problems = run_after(ctx)
  if problems.size > 0
    deliver(after_record(problems))
    System.exit(1)
  end
  fields: Map[String, JSON.Value] = {"event": JSON.from("skip"), "reason": JSON.from(clip(reason))}
  deliver(record_text(fields))
  System.exit(0)
  ctx
end

## Returns the context with `value` saved under `name`, for the later steps of the same scenario.
def set(ctx: Context, name: String, value: JSON.Value) -> Context
  with_state(ctx, ctx.scenario.state.put(name, value))
end

## Returns the value saved under `name`, or an error when there is none.
def get(ctx: Context, name: String) -> Result[JSON.Value]
  ctx.scenario.state.get(name).to_result("missing scenario state")
end

## Returns the context with `service` kept under `name`, for the later steps of the same scenario. A service is a
## function from a request to a result, both JSON: the way to keep a value that is not JSON, such as an open database
## connection, which the function captures. The handles close when the scenario's child VM ends with the scenario.
def keep(ctx: Context, name: String, service: Fn[JSON.Value, Result[JSON.Value]]) -> Context
  with_services(ctx, ctx.scenario.services.put(name, service))
end

## Calls the service kept under `name` with `request` and returns its result, or an error when there is none.
def call(ctx: Context, name: String, request: JSON.Value) -> Result[JSON.Value]
  found = ctx.scenario.services.get(name)
  return error("missing scenario service", kind: "argument") if found.none?
  found.unwrap!.call(request)
end

## Returns the context with the environment variable `name` set to `value` for the program that `given_program` starts
## later, on top of the environment `agentica test` runs in. The scenario's own environment does not change, and the
## variable does not reach any other scenario. Setting a name again replaces its value; on Windows, where names ignore
## case, `"Path"` and `"PATH"` are one name, and two names that differ only in the case of a letter outside ASCII
## (`"Ä"`, `"ä"`) make `given_program` fail. It must come before `given_program`. `name` must be nonempty and
## cannot contain `=` or a NUL byte, `value` cannot contain a NUL byte, and the names the VM owns (`AGENTICA_CHANNEL`,
## `AGENTICA_VM_METRICS`, `AGENTICA_VM_METRICS_FILE`, `UV_USE_IO_URING`) cannot be set.
def given_env(ctx: Context, name: String, value: String) -> Context
  not_started(ctx, "the environment")
  if name == "" or name.include?("=") or has_nul?(name) or has_nul?(value)
    halt(
      ctx,
      "RUNTIME-BDD-CONTEXT",
      "an environment variable name must be nonempty and cannot contain = or NUL, and its value cannot contain NUL",
    )
  end
  if VM_ENV_NAMES.any? do |owned| same_env_name?(owned, name) end
    halt(ctx, "RUNTIME-BDD-CONTEXT", "the environment variable #{name} belongs to the VM and cannot be set")
  end
  # Where names ignore case the old spelling goes first: the child would get both and could see either.
  env = ctx.scenario.env.filter do |key, _| !same_env_name?(key, name) end
  with_launch(ctx, env.put(name, value), ctx.scenario.arguments)
end

## Returns the context with `value` added to the command-line arguments of the program that `given_program` starts
## later: the program reads them with `System.args`, in the order of the calls. It must come before `given_program`.
def given_argument(ctx: Context, value: String) -> Context
  not_started(ctx, "the arguments")
  with_launch(ctx, ctx.scenario.env, ctx.scenario.arguments.push(value))
end

## Returns the context with `hook` registered to run when the scenario ends, whether it passed, failed or was skipped.
## Hooks run in the reverse order of registration, in the child process of the scenario, before the program under test
## is stopped. A hook gets the context at the end of the scenario and returns `error(message)` when its cleanup fails.
## The hook is kept in the context this returns: a step that fails on an older context does not run it.
## A failed hook fails a passing scenario and is added to the message of a failing one. The other hooks still run, also
## when a hook crashes or fails a `BDD` check, on its own context or on one it captured earlier. Hooks do not run when
## the process itself ends: a crash in a step, the scenario's time limit or `System.exit`.
def after(ctx: Context, hook: Fn[Context, Result[Void]]) -> Context = with_after(ctx, ctx.scenario.after.push(hook))

## Starts the Agentica program at `path`, relative to the feature file, and returns the context that holds it. It runs
## with the environment variables and arguments given before it. One program may start per scenario.
def given_program(ctx: Context, path: String) -> Context
  case ctx.scenario.program
    Program.Running(_) -> halt(ctx, "RUNTIME-BDD-CONTEXT", "only one program may start per scenario")
    Program.NotStarted -> return start(ctx, path)
  end
  ctx
end

## Sends `text` and a newline to the program's input.
def when_line(ctx: Context, text: String) -> Context = send(ctx, "#{text}\n")

## Sends `text` to the program's input as it is.
def when_input(ctx: Context, text: String) -> Context = send(ctx, text)

## Closes the program's input.
def when_eof(ctx: Context) -> Context
  p = program(ctx)
  closed = Process.close_stdin(p, 5000)
  check(ctx, closed.ok?, closed.message)
  ctx
end

## Returns the next output line of the program, waiting up to `timeout_ms` milliseconds. It is an error when the output
## ended or no line came in time.
def read_line(ctx: Context, timeout_ms: Int) -> Result[String]
  line = raw_line(ctx, timeout_ms)
  return line if line.ok?
  if line.message == ended_text()
    return error("stdout ended before a line", kind: "process.eof")
  elsif line.message == timed_out_text()
    return error("no line within #{timeout_ms} milliseconds", kind: "process.timeout")
  end
  check(ctx, false, line.message)
  line
end

## Checks that the next output line of the program is `expected`, waiting up to `timeout_ms` milliseconds.
def then_line(ctx: Context, expected: String, timeout_ms: Int) -> Context
  compare_text(ctx, next_line(ctx, timeout_ms), expected)
end

## Checks that the next output line and `expected` are the same JSON value, in any key order, waiting up to
## `timeout_ms` milliseconds.
def then_json_line(ctx: Context, expected: String, timeout_ms: Int) -> Context
  actual = next_line(ctx, timeout_ms)
  left = JSON.parse(expected)
  right = JSON.parse(actual)
  if not left.ok? or not right.ok?
    halt(ctx, "RUNTIME-BDD-JSON", "expected and received lines must be valid JSON")
    return ctx
  end
  compare(ctx, Test.eq(right.unwrap!, left.unwrap!), JSON.encode(left.unwrap!), JSON.encode(right.unwrap!))
end

## Checks that the program is still running with its input open.
def then_stdin_open(ctx: Context) -> Context
  p = program(ctx)
  wanted = "open stdin and active program"
  state = "closed stdin or stopped program"
  if Process.send(p, "", 5000).ok? and not Process.wait(p, 1).ok?
    state = wanted
  end
  compare(ctx, Test.eq(state, wanted), wanted, state)
end

## Waits up to `timeout_ms` milliseconds for the program to exit and checks that its exit code is `code`.
def then_exit(ctx: Context, code: Int, timeout_ms: Int) -> Context
  p = program(ctx)
  positive(ctx, timeout_ms)
  status = Process.wait(p, timeout_ms)
  check(ctx, status.ok?, status.message)
  finished(ctx, p)
  actual = status.unwrap!
  compare(ctx, Test.eq(actual, code), code.inspect, actual.inspect)
end

## Checks that the output no line step has read yet is `expected`. The program must have exited.
def then_stdout(ctx: Context, expected: String) -> Context
  compare_text(ctx, finished(ctx, exited(ctx, program(ctx))).stdout, expected)
end

## Checks that the whole error output is `expected`. The program must have exited.
def then_stderr(ctx: Context, expected: String) -> Context
  compare_text(ctx, finished(ctx, exited(ctx, program(ctx))).stderr, expected)
end

## Checks that the output no line step has read yet includes `expected` as a substring. The program must have exited.
def then_stdout_includes(ctx: Context, expected: String) -> Context
  compare_includes(ctx, finished(ctx, exited(ctx, program(ctx))).stdout, expected)
end

## Checks that the whole error output includes `expected` as a substring. The program must have exited.
def then_stderr_includes(ctx: Context, expected: String) -> Context
  compare_includes(ctx, finished(ctx, exited(ctx, program(ctx))).stderr, expected)
end

private

# The variables the VM owns, which `Process.spawn_captured` refuses (`reserved_names` in vm/process.c).
VM_ENV_NAMES = ["AGENTICA_CHANNEL", "AGENTICA_VM_METRICS", "AGENTICA_VM_METRICS_FILE", "UV_USE_IO_URING"]

# The variables that change what the front end builds, as the bytecode cache keys them (`inputs_digest` in
# compiler/io/cache_files.agc: where packages and libraries are found, and the C compiler of a native module), and
# PATH, which finds that compiler when CC names no path (the cache keys on the file it finds). The others it reads
# (AGENTICA_BUILD_DIR, TMPDIR) only say where it keeps files.
COMPILE_ENV = [
  "AGENTICA_PATH",
  "XDG_DATA_HOME",
  "XDG_CACHE_HOME",
  "HOME",
  "LOCALAPPDATA",
  "CC",
  "CPATH",
  "C_INCLUDE_PATH",
  "CPLUS_INCLUDE_PATH",
  "LIBRARY_PATH",
  "PATH",
]

struct Settings
  base: String
  agentica: List[String]
  seeded: Bool
  seed: Int
  # The folder of the run where the programs under test are compiled once for every scenario (`compiled`), or "" for
  # none: each start then goes through the front end.
  programs: String
  # The step budget of the scenario.
  steps: Int
  # The feature of the scenario: its file, name and tags, and what `before_all` returned, as JSON text.
  feature: String = ""
  feature_name: String = ""
  feature_tags: List[String] = []
  feature_state: String = "null"
end

# A feature that a worker has set up: its `before_all` task waits on `stop` and then runs `after_all`.
struct Live
  key: String
  state: JSON.Value
  stop: Channel[Bool]
  task: Task[Result[Void]]
end

struct StepLine
  index: Int
  definition: Int
  pattern: String
  captures: List[String]
  doc: JSON.Field[String]
  table: JSON.Field[List[List[String]]]
end

enum Program
  NotStarted
  Running(Process)
end

# `closing` is one channel for the whole scenario, closed when the after hooks start: from then on a failed check ends
# the hook it runs in, not the scenario, on every context, also one that a hook captured when it was registered.
struct Scenario
  settings: Settings
  state: Map[String, JSON.Value]
  services: Map[String, Fn[JSON.Value, Result[JSON.Value]]]
  step: StepLine
  program: Program
  env: Map[String, String]
  arguments: List[String]
  after: List[Fn[Context, Result[Void]]]
  closing: Channel[Bool]
end

def predefined() -> List[Step]
  [
    step("the Agentica program {string}") do |ctx, args| given_program(ctx, args[0]) end,
    step("the environment variable {string} is {string}") do |ctx, args| given_env(ctx, args[0], args[1]) end,
    step("the program argument {string}") do |ctx, args| given_argument(ctx, args[0]) end,
    step("I send a line:") do |ctx, _| when_line(ctx, doc_string(ctx)) end,
    step("I send the line {string}") do |ctx, args| when_line(ctx, args[0]) end,
    step("I send input:") do |ctx, _| when_input(ctx, doc_string(ctx)) end,
    step("I close stdin") do |ctx, _| when_eof(ctx) end,
    step("I receive a line within {int} milliseconds:") do |ctx, args|
      then_line(ctx, doc_string(ctx), args[0].to_i!)
    end,
    step("I receive the line {string} within {int} milliseconds") do |ctx, args|
      then_line(ctx, args[0], args[1].to_i!)
    end,
    step("I receive a JSON line within {int} milliseconds:") do |ctx, args|
      then_json_line(ctx, doc_string(ctx), args[0].to_i!)
    end,
    step("stdin remains open") do |ctx, _| then_stdin_open(ctx) end,
    step("the program exits with code {int} within {int} milliseconds") do |ctx, args|
      then_exit(ctx, args[0].to_i!, args[1].to_i!)
    end,
    step("stdout is:") do |ctx, _| then_stdout(ctx, doc_string(ctx)) end,
    step("stderr is:") do |ctx, _| then_stderr(ctx, doc_string(ctx)) end,
    step("stdout includes:") do |ctx, _| then_stdout_includes(ctx, doc_string(ctx)) end,
    step("stderr includes:") do |ctx, _| then_stderr_includes(ctx, doc_string(ctx)) end,
  ]
end

# One scenario, then the child exits.
def single(all: List[Step], hooks: Optional[Hooks]) -> Void
  init = Process.parent_read_line(idle_ms())
  if not init.ok?
    System.exit(0)
  end
  live = open_feature(hooks, init.unwrap!)
  serve(all, init.unwrap!, live)
  if live.some?
    ended = close_feature(live.unwrap!)
    if not ended.ok?
      deliver(hook_record("RUNTIME-BDD-AFTER-ALL", ended.message))
      System.exit(1)
    end
  end
  System.exit(0)
end

# Scenarios one after another, each in a task of its own: its end closes the handles it opened, the program under test
# among them. As in a child of its own, the task is not in Task.pending_count.
# `done` tells the runner whether the next scenario may run here: not when a task of this one is still running or
# crashed unobserved. Any other end of a scenario (a failure, a skip, a crash) ends the worker, as it ends a child.
# `done` also says whether a feature is set up (`live`). The runner sends `stop` when the worker leaves that feature
# or the lane ends: `after_all` runs and `stopped` (or a failure) answers.
def work(all: List[Step], hooks: Optional[Hooks]) -> Void
  live: Optional[Live] = none
  init = Process.parent_read_line(idle_ms())
  while init.ok?
    text = init.unwrap!
    if text == "stop"
      answer = "{\"event\":\"stopped\"}\n"
      if live.some?
        ended = close_feature(live.unwrap!)
        live = none
        if not ended.ok?
          answer = hook_record("RUNTIME-BDD-AFTER-ALL", ended.message)
        end
      end
      deliver(answer)
      init = Process.parent_read_line(idle_ms())
      next
    end

    if live.none?
      live = open_feature(hooks, text)
    end
    played: Task[Result[Void]] = Task.spawn do
      BddScenario.uncount()
      serve(all, text, live)
      ok()
    end

    if not Task.await(played).ok?
      System.exit(1)
    end
    # The scenario's budget may be spent: what is left of this one is the worker's own.
    BddScenario.budget(1000000)
    reuse = Task.pending_count() == 0 and not Task.unobserved_crash().ok?
    fields: Map[String, JSON.Value] = {
      "event": JSON.from("done"),
      "reuse": JSON.from(reuse),
      "live": JSON.from(live.some?),
    }

    deliver(record_text(fields))
    if not reuse
      System.exit(0)
    end
    init = Process.parent_read_line(idle_ms())
  end
  if live.some?
    _ = close_feature(live.unwrap!)
  end
  System.exit(0)
end

# Runs `before_all` of `hooks` for the feature that the settings line `text` names, in a task of its own that
# BddScenario.uncount leaves out of Task.pending_count and that stays on `stop`. A failure of the hook ends the
# scenario at once (`abort`); a line that is not settings is left to `serve`, which reports it.
def open_feature(hooks: Optional[Hooks], text: String) -> Optional[Live]
  settings = JSON.decode(text, Settings)
  return none if hooks.none? or not settings.ok?

  feature = Feature(name: settings.unwrap!.feature_name, tags: settings.unwrap!.feature_tags)
  made: Channel[Result[JSON.Value]] = Channel.new(2)
  stop: Channel[Bool] = Channel.new(1)
  before = hooks.unwrap!.before_all
  after = hooks.unwrap!.after_all
  task: Task[Result[Void]] = Task.spawn do
    BddScenario.uncount()
    state = before.call(feature)
    _ = made.send(state, send_ms())
    outcome: Result[Void] = ok()
    if state.ok?
      _ = stop.recv(idle_ms())
      outcome = after.call(feature, state.unwrap!)
    end
    outcome
  end

  Task.monitor(task, made) do |down|
    gone: Result[JSON.Value] = error("the hook crashed: #{down.code} #{down.message}", kind: "task.crashed")
    gone
  end

  first = made.recv(25000)
  if not first.ok? or not first.unwrap!.ok?
    reason = first.message
    if first.ok?
      reason = first.unwrap!.message
    elsif reason == "channel: timed out"
      reason = "it did not finish within 25 seconds"
    end
    Task.cancel(task)
    _ = Task.await(task)
    abort("RUNTIME-BDD-BEFORE-ALL", clip("before_all of the feature failed: #{reason}"))
  end
  some(Live(key: settings.unwrap!.feature, state: first.unwrap!.unwrap!, stop: stop, task: task))
end

# Tells the `before_all` task to run `after_all` and gives what it returned: an error when it failed or crashed.
def close_feature(live: Live) -> Result[Void]
  _ = live.stop.send(true, send_ms())
  Task.await(live.task)
end

def hook_record(code: String, message: String) -> String
  fields: Map[String, JSON.Value] = {
    "event": JSON.from("fail"),
    "code": JSON.from(code),
    "message": JSON.from(clip("after_all of the feature failed: #{message}")),
  }

  record_text(fields)
end

# One step per channel line until the runner closes the channel or sends `end`; a failure has already ended the run
# with a fail record. The after hooks run at the end, so a hook that fails turns a passing scenario into a failed one.
# Whether it runs in a child or a worker, and whatever `main` did before `BDD.run`, a scenario starts with the random
# numbers of the run's seed and its own step budget.
def serve(all: List[Step], init: String, live: Optional[Live]) -> Void
  decoded = JSON.decode(init, Settings)
  if not decoded.ok?
    abort("RUNTIME-BDD-INFRA", "invalid scenario settings: #{decoded.message}")
  end
  settings = decoded
  if live.some?
    settings = ok(decoded.unwrap!.with(feature_state: JSON.encode(live.unwrap!.state)))
  end
  BddScenario.srand(Random.seed())
  BddScenario.budget(settings.unwrap!.steps)
  blank = StepLine(
    index: 0,
    definition: 0,
    pattern: "",
    captures: [],
    doc: JSON.Field.Absent,
    table: JSON.Field.Absent,
  )

  no_hooks: List[Fn[Context, Result[Void]]] = []

  ctx = Context(
    scenario: Scenario(
      settings: settings.unwrap!,
      state: {},
      services: {},
      step: blank,
      program: Program.NotStarted,
      env: {},
      arguments: [],
      after: no_hooks,
      closing: Channel.new(1),
    ),
  )

  line = Process.parent_read_line(idle_ms())
  while line.ok? and line.unwrap! != "end"
    found = JSON.decode(line.unwrap!, StepLine)
    if not found.ok?
      halt(ctx, "RUNTIME-BDD-INFRA", "invalid step line: #{found.message}")
    end
    current = found.unwrap!
    if current.definition < 0 or current.definition >= all.size or all[current.definition].pattern != current.pattern
      halt(ctx, "RUNTIME-BDD-INFRA", "the step program built a different list of steps: #{current.pattern}")
    end
    ctx = all[current.definition].handler.call(with_step(ctx, current), current.captures)
    check_tasks("await pending tasks before returning from a BDD handler") do |code, message|
      halt(ctx, code, message)
    end

    probe(ctx)
    fields: Map[String, JSON.Value] = {"event": JSON.from("end"), "index": JSON.from(current.index)}
    deliver(record_text(fields))
    line = Process.parent_read_line(idle_ms())
  end
  problems = run_after(ctx)
  if problems.size > 0
    deliver(after_record(problems))
    System.exit(1)
  end
end

# Runs the after hooks, the last registered first, each in its own task so that a crash or a failed `BDD` check in one
# (`finish` crashes the task once the scenario is closing) leaves the others to run. Returns the problem of each hook
# that failed. The `after` record tells the runner that hooks run, so a time limit reached from here is theirs.
def run_after(ctx: Context) -> List[String]
  ctx.scenario.closing.close
  problems: List[String] = []
  if ctx.scenario.after.size > 0
    emit("after")
  end
  for hook in ctx.scenario.after.reverse
    outcome = Task.await(Task.spawn do hook.call(ctx) end)
    if not outcome.ok?
      problems = problems.push(outcome.message)
    end
  end
  problems
end

def after_record(problems: List[String]) -> String
  fields: Map[String, JSON.Value] = {
    "event": JSON.from("fail"),
    "code": JSON.from("RUNTIME-BDD-AFTER"),
    "message": JSON.from(clip("after hook failed: #{problems.join("; ")}")),
  }

  record_text(fields)
end

# Ends the scenario when a task is still running (with `pending` as the message) or crashed unobserved. `fail` ends it:
# `abort` before the scenario's context exists, `halt` once it does, so the after hooks run.
def check_tasks(pending: String, fail: Fn[String, String, Void]) -> Void
  if Task.pending_count() > 0
    fail.call("RUNTIME-BDD-PENDING-TASKS", pending)
  end
  crash = Task.unobserved_crash()
  if crash.ok?
    fail.call("RUNTIME-TASK-CRASHED", crash.unwrap!)
  end
end

def check_start() -> Void
  check_tasks("await pending tasks before calling BDD.run") do |code, message| abort(code, message) end
end

def probe(ctx: Context) -> Void
  case ctx.scenario.program
    Program.Running(p) ->
      peek = Process.read_bytes(p, 0, 1000)
      if not peek.ok? and peek.message == over_text()
        halt(ctx, "RUNTIME-BDD-OUTPUT-LIMIT", "program output exceeds 1 MiB")
      end
    Program.NotStarted -> return
  end
end

def start(ctx: Context, path: String) -> Context
  settings = ctx.scenario.settings
  joined: Result[String] = ok(path)
  if not path.start_with?("/")
    joined = Path.join([settings.base, path])
  end
  file = Path.resolve(joined.unwrap_or(path)).unwrap_or(path)
  info = File.stat(file, 5000)
  # Under --deny-fs this VM cannot look at the file; the agentica command below reads it and says when it is missing.
  seen = info.ok? or !info.message.start_with?("denied:")
  if !file.end_with?(".agc") or (seen and !(info.ok? and info.unwrap!.kind == "file"))
    halt(ctx, "RUNTIME-BDD-PROGRAM", "expected an existing .agc program")
  end
  if settings.agentica.size == 0
    halt(ctx, "RUNTIME-BDD-INFRA", "Agentica executable is unavailable")
  end
  flags: List[String] = []
  if settings.seeded
    flags = flags.concat(["--seed", settings.seed.to_s])
  end
  options = Process.Options(chdir: settings.base, env: ctx.scenario.env)
  # No --max-steps: the program runs as `agentica FILE.agc` does. A runaway program ends with its scenario, whose
  # deadline and `within N milliseconds` steps are the limits.
  launch = settings.agentica.drop(1).concat(flags)
  args = launch.concat([file])
  bytecode = compiled(settings, file, ctx.scenario.env, options)
  if bytecode.ok?
    args = ["run"].concat(launch).concat(source_root(file)).concat(["--", bytecode.unwrap!])
  end
  args = args.concat(ctx.scenario.arguments)
  spawned = Process.spawn_captured(settings.agentica[0], args, options)
  if not spawned.ok?
    if spawned.message == "process: executable is unavailable"
      halt(ctx, "RUNTIME-BDD-INFRA", "Agentica executable is unavailable")
    end
    halt(ctx, "RUNTIME-BDD-IO", spawned.message)
  end
  Context(
    scenario: Scenario(
      settings: settings,
      state: ctx.scenario.state,
      services: ctx.scenario.services,
      step: ctx.scenario.step,
      program: Program.Running(spawned.unwrap!),
      env: ctx.scenario.env,
      arguments: ctx.scenario.arguments,
      after: ctx.scenario.after,
      closing: ctx.scenario.closing,
    ),
  )
end

# The bytecode of the program `file`, compiled once per run for every scenario that starts it: `agentica
# compile` (with the bytecode cache, so an unchanged program is not compiled again) writes a name of its own,
# which is then renamed to the name of the program. One scenario compiles it and those that start meanwhile
# wait for it (`lock_program`). The name counts the real path and text of `file` and the environment that
# changes what the front end builds (`compile_env_line`), so a step that rewrites the program or sets
# AGENTICA_PATH gets a new compile, but a change to a file it imports during the run does not. `compile` gets
# the run's words, as `agentica FILE.agc` did (the --deny-* flags, --sandbox, --max-heap SIZE and --max-depth
# N): under the --deny-* flags it refuses a native module that needs a build instead of building it. An error
# means: start through the front end, as `agentica FILE.agc` does. That is the way for a program that does not
# compile (the front end prints its diagnostic), under `--deny-fs` (no file here can be looked at) and when the
# runner gave no folder.
def compiled(settings: Settings, file: String, env: Map[String, String], options: Process.Options) -> Result[String]
  return error("no folder for compiled programs", kind: "argument") if settings.programs == ""

  real = try Path.real(file)
  text = try File.read_text(real, 5000)
  key = OpenSSL.Digest.sha256_hexdigest("#{real}\n#{compile_env_line(env)}\n#{text}".bytes)
  target = try Path.join([settings.programs, "#{key}.agcb"])
  return ok(target) if File.stat(target, 5000).ok?

  lock = lock_program("#{target}.lock")
  made = compiled_to(target, real, settings, options)
  if lock.ok?
    _ = File.close(lock.unwrap!, 5000)
  end
  made
end

# The lock of a program that is being compiled, taken when nobody else holds it. The
# system releases it with the process that holds it, so a scenario that is killed or
# passes its limit leaves the compile to the next one. The waits grow, so a long one costs
# few steps of the scenario's budget. An error means no lock: the caller compiles without
# it.
def lock_program(path: String) -> Result[File.Handle]
  lock = try File.open(path, "append", 5000)
  pause = 10
  while not try File.try_lock(lock, 5000)
    Task.sleep(pause)
    pause = [pause * 2, 200].min.unwrap!
  end
  ok(lock)
end

# Compiles `real` to `target`, unless another scenario did or failed while this one waited for the lock.
def compiled_to(target: String, real: String, settings: Settings, options: Process.Options) -> Result[String]
  return ok(target) if File.stat(target, 5000).ok?

  failed = "#{target}.failed"
  return error("the program does not compile", kind: "process.failed") if File.stat(failed, 5000).ok?

  own = try claimed(target)
  args = settings.agentica.drop(1).concat(["compile", real, "-o", own])
  spawned = Process.spawn_captured(settings.agentica[0], args, options)
  case spawned
    ok(_) -> nil
    error(e) ->
      _ = Path.remove(own, 5000)
      return error(e)
  end

  started = spawned.unwrap!
  code = Process.wait(started, idle_ms())
  Process.close(started)
  if !code.ok? or code.unwrap! != 0
    _ = Path.remove(own, 5000)
    marked = File.open(failed, "create_private", 5000)
    if marked.ok?
      _ = File.close(marked.unwrap!, 5000)
    end
    return error("the program does not compile", kind: "process.failed")
  end

  return ok(own) if !publish(own, target).ok?

  ok(target)
end

# Windows can refuse a rename while another process (a scanner, an indexer) holds the file for a moment, so it is tried
# again there. An error that stays leaves the scenario its own file.
def publish(own: String, target: String) -> Result[Void]
  moved = Path.rename(own, target, 5000)
  for _ in 0...4
    break if System.os() != "windows" or !held?(moved)

    Task.sleep(30)
    moved = Path.rename(own, target, 5000)
  end

  moved
end

# A sharing violation is `io.failed` and a refused access is `io.permission_denied`. A name that is taken stays taken.
def held?(moved: Result[Void]) -> Bool
  case moved
    ok(_) -> false
    error(e) -> e.kind == "io.failed" or e.kind == "io.permission_denied"
  end
end

# Those of COMPILE_ENV that the scenario sets (`given_env`), with their values. The rest come from the environment of
# the run, which is the same for every scenario, so they need no place in the key.
def compile_env_line(env: Map[String, String]) -> String
  lines: List[String] = []
  for name in COMPILE_ENV
    given = env.filter do |key, _| same_env_name?(key, name) end
    if given.size > 0
      lines = lines.push("#{name}=#{given.values[0].inspect}")
    end
  end

  lines.join(" ")
end

# A new file beside `target` that this task alone writes: the pid of the step child and a number, made with
# `create_private` so two tasks of one child never share it.
def claimed(target: String) -> Result[String]
  for n in 0...64
    name = "#{target}.#{System.pid()}-#{n}"
    made = File.open(name, "create_private", 5000)
    if made.ok?
      _ = File.close(made.unwrap!, 5000)
      return ok(name)
    end
  end

  error("no free name for the compiled program", kind: "io.exists")
end

# `--source-root` for the bytecode of `file`, as the front end gives it for an absolute path: the folder of its real
# path, so a runtime error names the file as `agentica FILE.agc` would. None when the path cannot be resolved.
def source_root(file: String) -> List[String]
  real = Path.real(file)
  return [] if !real.ok?

  path = real.unwrap!
  parts = path.split("/")
  tail = parts[parts.size - 1].length
  return [] if tail == path.length

  return ["--source-root", "/"] if tail + 1 == path.length

  ["--source-root", path.slice(0, path.length - tail - 1)]
end

# Environment and arguments are read when the program starts, so a later call would silently change nothing.
def not_started(ctx: Context, what: String) -> Void
  case ctx.scenario.program
    Program.Running(_) -> halt(ctx, "RUNTIME-BDD-CONTEXT", "#{what} must be set before the program starts")
    Program.NotStarted -> return
  end
end

def program(ctx: Context) -> Process
  found: Result[Process] = error("start a program before using its streams")
  case ctx.scenario.program
    Program.Running(p) -> found = ok(p)
    Program.NotStarted -> halt(ctx, "RUNTIME-BDD-CONTEXT", found.message)
  end
  found.unwrap!
end

def send(ctx: Context, text: String) -> Context
  sent = Process.send(program(ctx), text, 5000)
  if not sent.ok? and sent.message == "process: stdin is closed"
    halt(ctx, "RUNTIME-BDD-CONTEXT", "stdin is already closed")
  end
  check(ctx, sent.ok?, sent.message)
  ctx
end

def raw_line(ctx: Context, timeout_ms: Int) -> Result[String]
  p = program(ctx)
  positive(ctx, timeout_ms)
  Process.read_line(p, timeout_ms)
end

def next_line(ctx: Context, timeout_ms: Int) -> String
  line = raw_line(ctx, timeout_ms)
  if not line.ok? and line.message == ended_text()
    halt(ctx, "RUNTIME-BDD-ASSERTION", "stdout ended before the expected line")
  end
  check(ctx, line.ok?, line.message)
  line.unwrap!
end

def exited(ctx: Context, p: Process) -> Process
  if not Process.wait(p, 1).ok?
    halt(ctx, "RUNTIME-BDD-CONTEXT", "complete output requires program exit")
  end
  p
end

def finished(ctx: Context, p: Process) -> Process.Output
  output = Process.output(p, 5000)
  check(ctx, output.ok?, output.message)
  check(ctx, output.unwrap!.closed, timed_out_text())
  if output.unwrap!.truncated
    halt(ctx, "RUNTIME-BDD-OUTPUT-LIMIT", "program output exceeds 1 MiB")
  end
  output.unwrap!
end

def positive(ctx: Context, timeout_ms: Int) -> Void
  if timeout_ms <= 0
    halt(ctx, "RUNTIME-BDD-TIMEOUT", "timeout must be a positive integer")
  end
end

# Ends the scenario child with a fail record for a failed stream operation.
def check(ctx: Context, fine: Bool, message: String) -> Void
  return if fine
  if message == timed_out_text()
    halt(ctx, "RUNTIME-BDD-TIMEOUT", "BDD operation timed out")
  elsif message == over_text() or message == "process: line exceeds 1048576 bytes"
    halt(ctx, "RUNTIME-BDD-OUTPUT-LIMIT", "program output exceeds 1 MiB")
  end
  halt(ctx, "RUNTIME-BDD-IO", message)
end

def compare_text(ctx: Context, actual: String, expected: String) -> Context
  compare(ctx, Test.eq(actual, expected), expected.inspect, actual.inspect)
end

# The failure shows the whole stream as `actual`, so a log scenario sees what the substring missed. Every text includes
# the empty one, so it would check nothing: it is refused.
def compare_includes(ctx: Context, actual: String, expected: String) -> Context
  if expected == ""
    halt(ctx, "RUNTIME-BDD-CONTEXT", "the text an includes step looks for must not be empty")
  end
  checked = Test.assert(actual.include?(expected), "the output does not include the text")
  compare(ctx, checked, "text including #{expected.inspect}", actual.inspect)
end

def compare(ctx: Context, checked: Result[Void], expected: String, actual: String) -> Context
  emit("assert")
  if not checked.ok?
    fields: Map[String, JSON.Value] = {
      "event": JSON.from("fail"),
      "code": JSON.from("RUNTIME-BDD-ASSERTION"),
      "message": JSON.from("BDD assertion failed"),
      "expected": JSON.from(clip(expected)),
      "actual": JSON.from(clip(actual)),
    }

    finish(ctx, fields)
  end
  ctx
end

def clip(text: String) -> String
  return text if text.length <= 65536
  "#{text.slice(0, 65536)}... (#{text.length - 65536} more characters)"
end

def with_state(ctx: Context, state: Map[String, JSON.Value]) -> Context
  Context(
    scenario: Scenario(
      settings: ctx.scenario.settings,
      state: state,
      services: ctx.scenario.services,
      step: ctx.scenario.step,
      program: ctx.scenario.program,
      env: ctx.scenario.env,
      arguments: ctx.scenario.arguments,
      after: ctx.scenario.after,
      closing: ctx.scenario.closing,
    ),
  )
end

def with_services(ctx: Context, services: Map[String, Fn[JSON.Value, Result[JSON.Value]]]) -> Context
  Context(
    scenario: Scenario(
      settings: ctx.scenario.settings,
      state: ctx.scenario.state,
      services: services,
      step: ctx.scenario.step,
      program: ctx.scenario.program,
      env: ctx.scenario.env,
      arguments: ctx.scenario.arguments,
      after: ctx.scenario.after,
      closing: ctx.scenario.closing,
    ),
  )
end

def with_step(ctx: Context, current: StepLine) -> Context
  Context(
    scenario: Scenario(
      settings: ctx.scenario.settings,
      state: ctx.scenario.state,
      services: ctx.scenario.services,
      step: current,
      program: ctx.scenario.program,
      env: ctx.scenario.env,
      arguments: ctx.scenario.arguments,
      after: ctx.scenario.after,
      closing: ctx.scenario.closing,
    ),
  )
end

def with_launch(ctx: Context, env: Map[String, String], arguments: List[String]) -> Context
  Context(
    scenario: Scenario(
      settings: ctx.scenario.settings,
      state: ctx.scenario.state,
      services: ctx.scenario.services,
      step: ctx.scenario.step,
      program: ctx.scenario.program,
      env: env,
      arguments: arguments,
      after: ctx.scenario.after,
      closing: ctx.scenario.closing,
    ),
  )
end

def with_after(ctx: Context, after: List[Fn[Context, Result[Void]]]) -> Context
  Context(
    scenario: Scenario(
      settings: ctx.scenario.settings,
      state: ctx.scenario.state,
      services: ctx.scenario.services,
      step: ctx.scenario.step,
      program: ctx.scenario.program,
      env: ctx.scenario.env,
      arguments: ctx.scenario.arguments,
      after: after,
      closing: ctx.scenario.closing,
    ),
  )
end

# True once the after hooks have started (`run_after`).
def closing?(ctx: Context) -> Bool = ctx.scenario.closing.closed?

def has_nul?(text: String) -> Bool = text.bytes.to_a.include?(0)

# True when two names are one variable for `Process.spawn_captured` on this system: byte for byte, except that on
# Windows ASCII case is ignored. Windows ignores the case of other letters too, by a table of its own that std/ cannot
# read; such twins stay in the map, and the VM refuses them when `given_program` spawns (`case_twins` in vm/process.c).
def same_env_name?(a: String, b: String) -> Bool
  return true if a == b
  return false if System.os() != "windows" or a.bytesize != b.bytesize
  ascii_folded(a) == ascii_folded(b)
end

def ascii_folded(name: String) -> List[Int] = name.bytes.to_a.map do |byte| ascii_lower(byte) end

def ascii_lower(byte: Int) -> Int
  return byte + 32 if byte >= 65 and byte <= 90
  byte
end

# Fails the scenario at once, for the failures that no hook can follow: before the scenario's context exists.
def abort(code: String, message: String) -> Void
  fields: Map[String, JSON.Value] = {
    "event": JSON.from("fail"),
    "code": JSON.from(code),
    "message": JSON.from(message),
  }

  deliver(record_text(fields))
  System.exit(1)
end

def halt(ctx: Context, code: String, message: String) -> Void
  fields: Map[String, JSON.Value] = {
    "event": JSON.from("fail"),
    "code": JSON.from(code),
    "message": JSON.from(message),
  }

  finish(ctx, fields)
end

# Ends the scenario with a fail record. The record goes first and the after hooks run after it, so a hook that hangs or
# dies cannot hide the failure; the runner reads on until the child exits and adds a failed hook to the message. In a
# hook (`closing?`) it crashes the hook's task instead, which `run_after` turns into that hook's problem.
def finish(ctx: Context, fields: Map[String, JSON.Value]) -> Void
  if closing?(ctx)
    code = JSON.string(fields["code"]).unwrap_or("")
    gone: Result[Void] = error("#{code}: #{JSON.string(fields["message"]).unwrap_or("")}")
    gone.unwrap!
  end
  deliver(record_text(fields))
  problems = run_after(ctx)
  if problems.size > 0
    deliver(after_record(problems))
  end
  System.exit(1)
end

def emit(event: String) -> Void
  fields: Map[String, JSON.Value] = {"event": JSON.from(event)}
  deliver(record_text(fields))
end

def deliver(text: String) -> Void
  IO.flush()
  sent = Process.parent_send(text, send_ms())
  if not sent.ok?
    if sent.message == "process: send exceeds 1048576 bytes"
      fields: Map[String, JSON.Value] = {
        "event": JSON.from("fail"),
        "code": JSON.from("RUNTIME-BDD-OUTPUT-LIMIT"),
        "message": JSON.from("handler output exceeds 1 MiB"),
      }

      _ = Process.parent_send(record_text(fields), send_ms())
    else
      IO.warn("BDD could not send a record to the runner: #{sent.message}")
    end
    System.exit(1)
  end
end

def idle_ms() -> Int = 86400000

def send_ms() -> Int = 5000

def record_text(fields: Map[String, JSON.Value]) -> String = "#{JSON.encode(JSON.object(fields))}\n"

def ended_text() -> String = "process: end of input"

def timed_out_text() -> String = "process: operation timed out"

def over_text() -> String = "process: output exceeds 1048576 bytes"
