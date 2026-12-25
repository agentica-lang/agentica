"""The functions of a native module that run on the main thread of the process (`main def`, #1475), and UI mode, the
form of a run that keeps that thread free for them (docs/vm/16-architecture.md §16.9, "The main thread").

The module is tests/fixtures/native/fake_ui.c, which asks the operating system which thread it runs on and has a run
loop of its own. A gate holds a main function at will, so no case here depends on how long a call takes. Each case runs
at one scheduler and at four.
"""
import json
import signal
import time

import pytest

from tests.agentica_test import TARGET_OS, WINDOWS, Child, cli, host_only, scaled, vm_environment
from tests.test_vm_native import NATIVE_CALLS, agentica, diagnostic, literal, program, shared_library

UI = """extern module "LIBRARY"
  resource Window
  ## Whether the call runs on the first thread of the process.
  main def main_here?() -> Bool
  compute def pool_here?() -> Bool
  def short_here?() -> Bool
  main def mark(n: Int) -> Int
  def marks() -> List[Int]
  main def held_item(items: List[String], index: Int) -> String
  main def window(id: Int) -> Window
  main def window_id(window: Window) -> Int
  main def use_window(window: Window) -> Void
  def windows_freed() -> Int
  def gate(on: Bool) -> Void
  def waiting() -> Int
  def most_at_once() -> Int
  resource Image
  compute def image(id: Int) -> Image
  main def window_of(image: Image) -> Window
  main def hold_window(window: Window) -> Int
  ## Blocks in the toolkit's loop until stop_loop or the end of the run.
  main def run(how: String) -> Void
  main def run_in(window: Window, how: String) -> Void
  main def run_over(image: Image, how: String) -> Void
  main def run_shows(image: Image, how: String) -> Window
  def image_under_lock(id: Int) -> Image
  def locks_held() -> Int
  main def modal() -> Void
  main def end_modal() -> Void
  def end_modals() -> Void
  def deepest_modal() -> Int
  def stop_loop() -> Void
  main def attach() -> Bool
  main def attach_none() -> Bool
  compute def attach_pool() -> Bool
  def attach_short() -> Bool
  main def drain() -> Bool
  compute def drain_elsewhere() -> Bool
  def tell_all() -> Void
  def windows_freed_right() -> Int
  def images_freed() -> Int
  def loops_begun() -> Int
  def modals_begun() -> Int
  def times_woken() -> Int
  def times_quit() -> Int
end

def until_waiting(n: Int) -> Void
  while waiting() < n
    Task.sleep(1)
  end
end

def start_loop(how: String) -> Task[Void]
  begun = loops_begun()
  looping = Task.spawn(-> { run(how) })
  while loops_begun() == begun
    Task.sleep(1)
  end
  return looping
end

def until_freed(n: Int) -> Void
  while windows_freed() < n
    Task.sleep(1)
  end
end

def here(_n: Int) -> Result[Bool]
  return ok(main_here?())
end

"""

both_counts = pytest.mark.parametrize("schedulers", ["1", "4"])


@pytest.fixture(scope="module")
def fake_ui(tmp_path_factory):
    return shared_library(tmp_path_factory, "fake_ui", *(["-Wl,-z,defs"] if TARGET_OS == "linux" else []))


def write_program(tmp_path, fake_ui, body, module=UI, name="ui.agc"):
    return program(tmp_path, (module + body).replace("LIBRARY", literal(fake_ui)), name)


def run_ui(tmp_path, fake_ui, body, schedulers, *flags, module=UI, env=None):
    path = write_program(tmp_path, fake_ui, body, module)
    return agentica("--json", "--schedulers", schedulers, *flags, path, env=env, timeout=scaled(60))


def assert_in_each_young_mode(tmp_path, fake_ui, body, schedulers, stdout):
    for young in ("off", "all") + (() if TARGET_OS == "windows" else ("check",)):
        result = run_ui(tmp_path, fake_ui, body, schedulers, env={"AGENTICA_GC_YOUNG": young})
        assert (result.code, result.stdout) == (0, stdout), (young, result.stderr)


def stopped(tmp_path, fake_ui, body, schedulers, number):
    """The lines that the program of BODY has on stderr when signal NUMBER ends it once it is ready."""
    path = write_program(tmp_path, fake_ui, body)
    log = tmp_path / "stderr.txt"
    with open(log, "wb") as stderr:
        vm = Child(cli() + ["--schedulers", schedulers, "--flush-timeout", "600000", str(path)], env=vm_environment(),
                   stderr=stderr)
        try:
            assert vm.next_line(scaled(20)) == "ready"
            vm.process.send_signal(number)
            assert vm.process.wait(scaled(20)) == -number
        finally:
            vm.stop()
    return log.read_text().splitlines()


# Also from the tasks of Task.map, from a block that a builtin runs, and in each way to start a program. While the lone
# calls of the loop run nothing else is alive, which is no stall.
@NATIVE_CALLS
@both_counts
def test_every_main_def_runs_on_the_first_thread(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  puts([main_here?(), pool_here?(), short_here?()])
  puts(Task.map([1, 2, 3, 4], 4, 5000, &here).all? do |r| r.unwrap! end)
  puts([1, 2].map do |_| main_here?() end)
  for n in 1..20
    mark(n)
  end
  puts(marks().size)
end
"""
    expected = "[true, false, false]\ntrue\n[true, true]\n20\n"
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    assert (result.code, result.stdout, result.stderr) == (0, expected, "")
    compiled = tmp_path / "ui.agcb"
    assert agentica("compile", tmp_path / "ui.agc", "-o", compiled).code == 0
    result = agentica("run", "--schedulers", schedulers, "--", compiled)
    assert (result.code, result.stdout, result.stderr) == (0, expected, "")
    test = UI + 'def test_main_thread() -> Result[Void]\n  Test.assert(main_here?(), "on the first thread")\nend\n'
    path = write_program(tmp_path, fake_ui, "", test, "ui_test.agc")
    result = agentica("test", path, env={"AGENTICA_SCHEDULERS": schedulers})
    assert result.code == 0 and "1 passed" in result.stdout, result.stdout + result.stderr


# With no main def the only scheduler is the first thread, as before; a main def that nothing calls, or the test switch,
# moves it.
@NATIVE_CALLS
@pytest.mark.parametrize("declared, switch, expected", [
    ("", None, "true\n"), ("  main def main_here?() -> Bool\n", None, "false\n"), ("", "1", "false\n"),
])
def test_only_a_program_with_a_main_def_leaves_the_first_thread(tmp_path, fake_ui, declared, switch, expected):
    module = 'extern module "LIBRARY"\n%s  def short_here?() -> Bool\nend\n\n' % declared
    body = "def main() -> Void\n  puts(short_here?())\nend\n"
    result = run_ui(tmp_path, fake_ui, body, "1", module=module, env={"AGENTICA_VM_TEST_MAIN_THREAD": switch})
    assert (result.code, result.stdout, result.stderr) == (0, expected, "")


@NATIVE_CALLS
def test_deny_native_refuses_a_block_with_only_a_main_def(tmp_path, fake_ui):
    module = 'extern module "LIBRARY"\n  main def main_here?() -> Bool\nend\n\n'
    result = run_ui(tmp_path, fake_ui, "def main() -> Void\n  puts(main_here?())\nend\n", "1", "--deny-native",
                    module=module)
    assert (diagnostic(result, 2)[0], result.stdout) == ("RUNTIME-NATIVE-DENIED", "")


# While one main function waits, timers, files and other tasks go on; the calls that came meanwhile then run one at a
# time, in the order they came (with several schedulers the order of the tasks' calls is not fixed).
@NATIVE_CALLS
@both_counts
def test_main_calls_run_in_order_beside_the_other_tasks(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  held = Task.spawn(-> { held_item(["one", "two"], 1) })
  until_waiting(1)
  queued: List[Task[Int]] = []
  for n in 1..6
    queued = queued.push(Task.spawn(&mark, n))
    Task.sleep(5)
  end
  File.write_text(System.args()[0], "written").unwrap!
  puts(File.read_text(System.args()[0]).unwrap!)
  puts([marks().size, pool_here?().to_s.size])
  gate(true)
  puts(Task.await(held))
  for t in queued
    Task.await(t)
  end
  puts([most_at_once()])
  puts(marks())
end
"""
    path = write_program(tmp_path, fake_ui, body)
    result = agentica("--schedulers", schedulers, path, tmp_path / "note.txt", timeout=scaled(60))
    *shown, marks = result.stdout.splitlines()
    assert (result.code, shown, result.stderr) == (0, ["written", "[0, 5]", "two@main", "[1]"], "")
    order = json.loads(marks)
    assert (order if schedulers == "1" else sorted(order)) == [1, 2, 3, 4, 5, 6]


# A cancelled call that runs goes on alone and its result, a resource, is freed once; one still queued never runs. An
# await with a time limit gives up without touching the call.
@NATIVE_CALLS
@both_counts
def test_a_cancelled_main_call_drops_its_result(tmp_path, fake_ui, schedulers):
    body = """def show(id: Int) -> Int
  return window_id(window(id))
end

def main() -> Void
  running = Task.spawn(&show, 1)
  until_waiting(1)
  queued = Task.spawn(&mark, 5)
  Task.sleep(20)
  puts(Task.await(running, 5))
  Task.cancel(running)
  Task.cancel(queued)
  gate(true)
  puts(mark(9))
  until_freed(1)
  Task.sleep(20)
  puts([marks(), [windows_freed(), windows_freed_right()]])
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    assert (result.code, result.stdout, result.stderr) == (0, "Await.TimedOut\n9\n[[9], [1, 1]]\n", "")


# The arguments of a main call are read in place while other tasks allocate and the collector runs, on a thread the
# collector does not know (in the check mode a read of a young chunk that the task let go faults).
@NATIVE_CALLS
@both_counts
def test_a_main_call_reads_its_arguments_while_the_collector_runs(tmp_path, fake_ui, schedulers):
    body = """def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-padpadpad".size
  end
  return t
end

def reader(seed: Int) -> String
  items: List[String] = []
  for i in 0...300
    items = items.push("item-#{i}-#{seed}")
  end
  return held_item(items, 299)
end

def main() -> Void
  reading = Task.spawn(&reader, churn(100))
  until_waiting(1)
  busy = [1, 2, 3].map do |_| Task.spawn(&churn, 60000) end
  GC.start()
  for t in busy
    Task.await(t)
  end
  GC.start()
  gate(true)
  puts(Task.await(reading))
end
"""
    assert_in_each_young_mode(tmp_path, fake_ui, body, schedulers, "item-299-1690@main\n")


# The run ends the same way with a main function that never returns, and a call queued behind it.
HELD = """def boom(n: Int) -> Int
  return [1][n]
end

def main() -> Void
  Task.spawn(-> { held_item(["a"], 0) })
  until_waiting(1)
  Task.spawn(&mark, 5)
  Task.sleep(5)
  puts("ready")
  IO.flush()
%send
"""


@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("end, flags, status, code", [
    ("", [], 0, None),
    ("  System.exit(3)\n", [], 3, None),
    ("  puts(boom(7))\n", [], 1, "RUNTIME-INDEX-OUT-OF-RANGE"),
    ("  puts(Task.await(Task.spawn(&boom, 7)))\n", [], 1, "RUNTIME-TASK-CRASHED"),
    ("  n = 0\n  while n >= 0\n    n += 1\n  end\n", ["--max-steps", "300000"], 1, "RUNTIME-STEP-LIMIT"),
])
def test_the_run_ends_while_a_main_call_runs(tmp_path, fake_ui, schedulers, end, flags, status, code):
    result = run_ui(tmp_path, fake_ui, HELD % end, schedulers, *flags)
    assert (result.code, result.stdout) == (status, "ready\n"), result.stderr
    if code:
        assert diagnostic(result, status)[0] == code


# The run ends while a main call holds a window: it waits for the call, frees the window once after it, and does not
# wait for the flush limit.
@NATIVE_CALLS
@both_counts
def test_the_end_of_the_run_waits_for_a_main_call_that_holds_a_resource(tmp_path, fake_ui, schedulers):
    body = """def use(id: Int) -> Void
  use_window(window(id))
end

def main() -> Void
  gate(true)
  Task.spawn(&use, 1)
  until_waiting(2)
  puts("ready")
end
"""
    start = time.monotonic()
    result = run_ui(tmp_path, fake_ui, body, schedulers, "--flush-timeout", "20000")
    assert (result.code, result.stdout, result.stderr.splitlines()) == (0, "ready\n", ["freed"])
    assert time.monotonic() - start < 20


@NATIVE_CALLS
@host_only(WINDOWS, "SIGTERM and SIGINT are POSIX signals; tests/test_windows_console_stop.py sends Ctrl+Break")
@both_counts
@pytest.mark.parametrize("number", [signal.SIGTERM, signal.SIGINT])
@pytest.mark.parametrize("held", [True, False])
def test_a_stop_signal_ends_a_run_in_ui_mode(tmp_path, fake_ui, schedulers, number, held):
    body = HELD % "  Task.sleep(30000)\n" if held else \
        'def main() -> Void\n  puts("ready")\n  IO.flush()\n  Task.sleep(30000)\nend\n'
    assert stopped(tmp_path, fake_ui, body, schedulers, number) == []


# The table and the program must agree on the mode, whichever side has the main function.
@NATIVE_CALLS
@pytest.mark.parametrize("declared, call", [
    ("def main_here?() -> Bool", "main_here?()"),
    ("compute def main_here?() -> Bool", "main_here?()"),
    ("main def short_here?() -> Bool", "short_here?()"),
    ("main def pool_here?() -> Bool", "pool_here?()"),
])
def test_a_function_of_another_mode_is_refused_at_the_first_call(tmp_path, fake_ui, declared, call):
    module = 'extern module "LIBRARY"\n  %s\nend\n\n' % declared
    result = run_ui(tmp_path, fake_ui, "def main() -> Void\n  puts(%s)\nend\n" % call, "1", module=module)
    assert diagnostic(result, 1) == ("RUNTIME-NATIVE-SIGNATURE", (2, 3))


# Bytecode may hold any signature. The word "main" with no import of Native.call_main, so in a run with no main pool, and
# on a signature that is not a module's, ends the run and never reaches a pool that is not there.
@NATIVE_CALLS
@pytest.mark.parametrize("declared, library, old, new", [
    ("def main_here?() -> Bool", "%s_____", "module () -> Bool main_here? %s_____", "main module () -> Bool main_here? %s"),
    ("main def main_here?() -> Bool", "%s", "main module (", "main modulo ("),
])
def test_a_main_signature_in_bad_bytecode_ends_the_run(tmp_path, fake_ui, declared, library, old, new):
    source = program(tmp_path, 'extern module "%s"\n  %s\nend\n\ndef main() -> Void\n  puts(main_here?())\nend\n' % (
        literal(library % fake_ui), declared))
    compiled = tmp_path / "ui.agcb"
    assert agentica("compile", source, "-o", compiled).code == 0
    old, new = (text.replace("%s", str(fake_ui)).encode() for text in (old, new))
    code = compiled.read_bytes()
    assert code.count(old) == 1 and len(old) == len(new)
    compiled.write_bytes(code.replace(old, new))
    result = agentica("run", "--json", "--", compiled, timeout=scaled(60))
    assert diagnostic(result, 1)[0] == "RUNTIME-INTERNAL"


# The loop serves the calls of every task, and those behind a call that runs a loop of its own; it does not use the env of
# another thread. Once it has returned, the program goes on, and may start it again.
@NATIVE_CALLS
@both_counts
def test_a_loop_serves_the_calls_of_the_other_tasks(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  for round in 1..2
    looping = start_loop("loop")
    puts(Task.map((1..40).to_a, 8, 30000, &here).all? do |r| r.unwrap! end)
    dialog = Task.spawn(-> { modal() })
    while modals_begun() < round
      Task.sleep(1)
    end
    puts([mark(round), marks().size])
    end_modal()
    Task.await(dialog)
    puts(drain_elsewhere())
    stop_loop()
    Task.await(looping)
    puts(main_here?())
  end
  puts([times_quit().to_s, drain().to_s])
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    rounds = "".join("true\n[%d, %d]\nfalse\ntrue\n" % (n, n) for n in (1, 2))
    assert (result.code, result.stdout, result.stderr) == (0, rounds + '["0", "false"]\n', "")


# So many dialogs open inside each other would use up the C stack: the ones past the limit wait, and none is lost.
@NATIVE_CALLS
@both_counts
def test_the_modal_loops_nest_up_to_a_limit(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  looping = start_loop("loop")
  dialogs = (1..300).to_a.map do |_| Task.spawn(-> { modal() }) end
  while modals_begun() < 32
    Task.sleep(1)
  end
  Task.sleep(20)
  open = modals_begun()
  end_modals()
  dialogs.each do |t| Task.await(t) end
  stop_loop()
  Task.await(looping)
  puts([open, deepest_modal(), modals_begun(), marks().size])
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    assert (result.code, result.stdout, result.stderr) == (0, "[32, 32, 300, 0]\n", "")


# A loop that never drains, as one that ends when the calls come: they run once it has returned, and woke it once.
@NATIVE_CALLS
@both_counts
def test_a_call_just_before_the_loop_returns_still_runs(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  looping = start_loop("sleepy")
  calls = [1, 2, 3].map do |n| Task.spawn(&mark, n) end
  while times_woken() == 0
    Task.sleep(1)
  end
  stop_loop()
  Task.await(looping)
  puts(calls.map do |t| Task.await(t) end)
  puts(times_woken())
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    assert (result.code, result.stdout, result.stderr) == (0, "[1, 2, 3]\n1\n", "")


@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("call", [
    "attach_pool()", "attach_short()", "attach_none()", 'run("twice")', 'run("raise")', 'run("badarg")',
    'start_loop("loop")\n  attach()',
])
def test_a_wrong_attach_or_drain_and_a_failed_loop_fail_the_call(tmp_path, fake_ui, schedulers, call):
    nested = call.startswith("start")
    body = """def stop_later() -> Void
  while loops_begun() == 0
    Task.sleep(1)
  end
  stop_loop()
end

def main() -> Void
  tell_all()
  %s
end
""" % (call if nested else "Task.spawn(&stop_later)\n  " + call)
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    # The exit does not wait for a loop that holds nothing, whose last line may come after the diagnostic.
    log = result.stderr.splitlines()
    codes = [json.loads(line)["code"] for line in log if line.startswith("{")]
    assert (result.code, codes, log.count("quit")) == (1, ["RUNTIME-NATIVE-ERROR"], nested), result.stderr


# However the run ends, the loop is asked to return once, and then the open windows are freed on its thread. A sleepy loop
# has calls and frees that wait behind it. A loop that returns by itself at that moment may miss the quit.
LOOPING = """def boom(n: Int) -> Int
  return [1][n]
end

def main() -> Void
  gate(true)
  windows = [1, 2, 3].map do |n| window(n) end
  tell_all()
  start_loop("%s")
  Task.spawn(&mark, 5)
  Native.close(windows[0])
  puts("ready")
  IO.flush()
%s
end
"""


def assert_loop_ended(log, asked=True):
    # A loop that drains may run the last free itself, and the exit does not wait for its last line.
    assert [line for line in log if line.startswith("freed")] == ["freed"] * 3, log
    assert log.count("quit") == 1 or (not asked and "quit" not in log), log
    assert not asked or "returned" not in log or log.index("quit") < log.index("returned"), log


@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("how", ["loop", "sleepy"])
@pytest.mark.parametrize("end, flags, status, code", [
    ("", [], 0, None),
    ("  stop_loop()", [], 0, None),
    ("  System.exit(3)", [], 3, None),
    ("  puts(boom(7))", [], 1, "RUNTIME-INDEX-OUT-OF-RANGE"),
    ("  n = 0\n  while n >= 0\n    n += 1\n  end", ["--max-steps", "300000"], 1, "RUNTIME-STEP-LIMIT"),
])
def test_the_end_of_the_run_ends_the_loop(tmp_path, fake_ui, schedulers, how, end, flags, status, code):
    result = run_ui(tmp_path, fake_ui, LOOPING % (how, end), schedulers, "--flush-timeout", "60000", *flags)
    assert (result.code, result.stdout) == (status, "ready\n"), result.stderr
    assert_loop_ended(result.stderr.splitlines(), "stop_loop" not in end)
    if code:
        assert code in result.stderr


@NATIVE_CALLS
@host_only(WINDOWS, "SIGTERM and SIGINT are POSIX signals; tests/test_windows_console_stop.py sends Ctrl+Break")
@both_counts
@pytest.mark.parametrize("number", [signal.SIGTERM, signal.SIGINT])
def test_a_stop_signal_ends_the_loop(tmp_path, fake_ui, schedulers, number):
    log = stopped(tmp_path, fake_ui, LOOPING % ("loop", "  Task.sleep(30000)"), schedulers, number)
    assert_loop_ended(log)


# A main call with no loop cannot be asked to return, so after a stop signal the frees behind it are left to the exit,
# with what their windows show and all that is older. The other resources are still freed.
@NATIVE_CALLS
@host_only(WINDOWS, "SIGTERM is a POSIX signal")
@both_counts
@pytest.mark.parametrize("windows, log", [
    ("windows = [window(1), window(2)]", ["image freed"]),
    ("windows = [window(1), window_of(image(2))]", []),
    ("windows = [window_of(image(2)), window(1)]", []),
])
def test_a_stop_signal_leaves_the_frees_behind_a_stuck_call(tmp_path, fake_ui, schedulers, windows, log):
    body = """def main() -> Void
  gate(true)
  _under = image(1)
  %s
  gate(false)
  tell_all()
  waiting_before = waiting()
  Task.spawn(-> { held_item(["a"], 0) })
  until_waiting(waiting_before + 1)
  Native.close(windows[0])
  puts("ready")
  IO.flush()
  Task.sleep(30000)
end
"""
    assert stopped(tmp_path, fake_ui, body % windows, schedulers, signal.SIGTERM) == log


# The window that a cancelled call gave, which no task takes, is freed at the end of the run before the image it shows.
@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("coverage", [True, False])
def test_the_dropped_window_of_the_loop_is_freed_before_its_image(tmp_path, fake_ui, schedulers, coverage):
    body = """def show() -> Void
  run_shows(image(1), "loop")
end

def main() -> Void
  tell_all()
  showing = Task.spawn(&show)
  while loops_begun() == 0
    Task.sleep(1)
  end
  Task.cancel(showing)
end
"""
    flags = ["--coverage", tmp_path / "coverage.json"] if coverage else []
    result = run_ui(tmp_path, fake_ui, body, schedulers, *flags)
    assert (result.code, result.stderr.splitlines()) == (0, ["quit", "returned", "freed", "image freed"])


# The end of a cancelled call that held a closed window comes while the end of the run frees something else: the window is
# still freed, before the image it shows.
@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("coverage", [True, False])
@pytest.mark.parametrize("shows", [
    "Task.spawn(&stop_later)\n  shown = run_shows(picture, \"loop\")", "shown = window(1)",
])
def test_a_window_let_go_during_the_end_of_the_run_is_freed_in_order(tmp_path, fake_ui, schedulers, coverage, shows):
    body = """def stop_later() -> Void
  while loops_begun() == 0
    Task.sleep(1)
  end
  stop_loop()
end

def main() -> Void
  gate(true)
  picture = image(1)
  %s
  start_loop("patient")
  woken = times_woken()
  using = Task.spawn(-> { use_window(shown) })
  while times_woken() == woken
    Task.sleep(1)
  end
  Task.cancel(using)
  Native.close(shown)
  _newer = image(2)
  tell_all()
  puts(Native.closed?(picture))
end
""" % shows
    flags = ["--coverage", tmp_path / "coverage.json"] if coverage else []
    result = run_ui(tmp_path, fake_ui, body, schedulers, *flags)
    frees = [line for line in result.stderr.splitlines() if "free" in line or "gone" in line]
    assert (result.code, frees) == (0, ["image freed", "freed", "image freed"])


# The wake runs with no lock of the VM held, so its lock may be one that a call holds while it makes a resource. The
# program does not sleep meanwhile: the scheduler that would wake it may be the one that the call blocks.
@NATIVE_CALLS
def test_a_wake_does_not_hold_up_a_call_that_has_its_lock(tmp_path, fake_ui):
    body = """def main() -> Void
  gate(true)
  start_loop("loop")
  shown = window(1)
  making = Task.spawn(-> { image_under_lock(1) })
  while locks_held() == 0
  end
  Native.close(shown)
  Task.await(making)
  until_freed(1)
  puts(windows_freed())
end
"""
    result = run_ui(tmp_path, fake_ui, body, "4")
    assert (result.code, result.stdout, result.stderr) == (0, "1\n", "")


# Out of memory ends the process at once, as in any run: no hook runs and nothing is freed.
@NATIVE_CALLS
@both_counts
def test_out_of_memory_ends_a_run_with_a_loop(tmp_path, fake_ui, schedulers):
    grow = "  all: List[String] = []\n  while all.size >= 0\n    all = all.push(\"row-#{all.size}\")\n  end"
    result = run_ui(tmp_path, fake_ui, LOOPING % ("sleepy", grow), schedulers, "--max-heap", "64M")
    assert (result.code, result.stdout) == (70, "ready\n") and "quit" not in result.stderr


# A loop that ignores the quit does not hold the exit, unless its call holds a window or a free waits behind it: then the
# exit waits for the flush limit, says so, and leaves the frees.
@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("start, waits", [
    ('start_loop("deaf")', False), ('start_in(window(1), "deaf")', True),
])
def test_a_loop_that_ignores_the_quit(tmp_path, fake_ui, schedulers, start, waits):
    body = """def start_in(window: Window, how: String) -> Void
  Task.spawn(-> { run_in(window, how) })
  while loops_begun() == 0
    Task.sleep(1)
  end
end

def main() -> Void
  gate(true)
  tell_all()
  %s
  puts("ready")
end
""" % start
    limit = 700 if waits else 60000
    begun = time.monotonic()
    result = run_ui(tmp_path, fake_ui, body, schedulers, "--flush-timeout", limit)
    took = time.monotonic() - begun
    assert (result.code, result.stdout, result.stderr.splitlines()[0]) == (0, "ready\n", "quit")
    assert "freed" not in result.stderr.splitlines() and "returned" not in result.stderr
    assert took >= limit / 1000 and len(result.stderr.splitlines()) == 2 if waits else took < limit / 1000, result.stderr


# A quit that blocks holds the exit up to the flush limit, and no longer.
@NATIVE_CALLS
@both_counts
def test_a_quit_that_blocks_does_not_hold_the_exit(tmp_path, fake_ui, schedulers):
    body = 'def main() -> Void\n  tell_all()\n  start_loop("stuck")\n  puts("ready")\nend\n'
    result = run_ui(tmp_path, fake_ui, body, schedulers, "--flush-timeout", "50")
    assert (result.code, result.stdout, result.stderr) == (0, "ready\n", "quit\n")


# The children are stopped before the quit, so a second stop signal ends the wait for one that blocks at once,
# not after the 3 seconds that it gives the children.
@NATIVE_CALLS
@host_only(WINDOWS, "SIGTERM is a POSIX signal")
@both_counts
def test_a_second_stop_signal_ends_a_quit_that_blocks(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  tell_all()
  start_loop("stuck")
  puts("ready")
  IO.flush()
  Task.sleep(30000)
end
"""
    vm = Child(cli() + ["--schedulers", schedulers, "--flush-timeout", "600000", write_program(tmp_path, fake_ui, body)],
               env=vm_environment(), capture_stderr=True)
    try:
        assert vm.next_line(scaled(20)) == "ready"
        vm.process.send_signal(signal.SIGTERM)
        assert vm.next_stderr_line(scaled(20)) == "quit"
        begun = time.monotonic()
        vm.process.send_signal(signal.SIGTERM)
        assert vm.process.wait(scaled(20)) == -signal.SIGTERM
        assert time.monotonic() - begun < 3
    finally:
        vm.stop()


# The image that a hook of the loop may use is not freed while that hook runs, also once the function has returned.
@NATIVE_CALLS
@both_counts
def test_a_late_quit_keeps_what_the_call_holds(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  tell_all()
  picture = image(1)
  Task.spawn(-> { run_over(picture, "late") })
  while loops_begun() == 0
    Task.sleep(1)
  end
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers, "--flush-timeout", "50")
    assert (result.code, result.stderr.splitlines()[:2]) == (0, ["quit", "returned"])
    assert "image freed" not in result.stderr and "native resources may not be freed" in result.stderr


# The quit comes once, so it ends the loop of an open dialog too.
@NATIVE_CALLS
@both_counts
def test_the_quit_ends_a_modal_loop_too(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  gate(true)
  tell_all()
  shown = window(1)
  Task.spawn(-> { run_in(shown, "loop") })
  while loops_begun() == 0
    Task.sleep(1)
  end
  Task.spawn(-> { modal() })
  while modals_begun() == 0
    Task.sleep(1)
  end
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers, "--flush-timeout", "60000")
    assert (result.code, result.stderr.splitlines()) == (0, ["quit", "returned", "freed"])


# The warning of the flush limit names native resources only when one was left: a listener is none.
@NATIVE_CALLS
@both_counts
def test_a_flush_limit_of_zero_says_nothing_with_nothing_to_free(tmp_path, schedulers):
    path = program(tmp_path, 'def main() -> Void\n  _l = TCP.listen("127.0.0.1", 0).unwrap!\n  System.exit(0)\nend\n')
    result = agentica("--json", "--flush-timeout", "0", "--schedulers", schedulers, path)
    assert (result.code, result.stdout, result.stderr) == (0, "", "")


# With a flush limit of 0 the end asks the loop to return and frees nothing itself.
@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("kept", ["window_of(image(1)), window(2)", "window(1), window(2)"])
def test_a_flush_limit_of_zero_frees_nothing(tmp_path, fake_ui, schedulers, kept):
    body = """def main() -> Void
  gate(true)
  kept = [%s]
  tell_all()
  start_loop("loop")
  puts(kept.size)
end
""" % kept
    result = run_ui(tmp_path, fake_ui, body, schedulers, "--flush-timeout", "0")
    assert (result.code, result.stdout) == (0, "2\n") and "freed" not in result.stderr.splitlines()
    assert result.stderr.startswith("quit\n") and '"flush_timeout_ms":0' in result.stderr


# A window is freed once, on the main thread, after the call that uses it; and the image that it shows, which is freed on
# another thread, only after it. The same at the end of a task and of the run.
@NATIVE_CALLS
@both_counts
@pytest.mark.parametrize("attached", [True, False])
def test_a_window_is_freed_on_the_main_thread_in_order(tmp_path, fake_ui, schedulers, attached):
    body = """def show(id: Int) -> Int
  return window_id(window_of(image(id)))
end

def main() -> Void
  %s
  picture = image(1)
  shown = window_of(picture)
  using = Task.spawn(-> { hold_window(shown) })
  until_waiting(1)
  Native.close(shown)
  Native.close(shown)
  Native.close(picture)
  puts([windows_freed(), images_freed()])
  gate(true)
  Task.await(using)
  mark(1)
  puts([windows_freed(), windows_freed_right()])
  for id in 2..9
    Task.await(Task.spawn(&show, id))
  end
  while images_freed() < 9
    Task.sleep(1)
  end
  puts([windows_freed(), windows_freed_right()])
  last = window_of(image(10))
  tell_all()
  puts(Native.closed?(last))
end
""" % ('start_loop("loop")' if attached else "")
    result = run_ui(tmp_path, fake_ui, body, schedulers)
    assert (result.code, result.stdout) == (0, "[0, 0]\n[1, 1]\n[9, 9]\nfalse\n"), result.stderr
    assert [line for line in result.stderr.splitlines() if line.startswith("freed")] == ["freed"]


# The collector never frees a resource, which its task owns, so windows that nothing names are freed at the task's end,
# also with collections all the time and frees that wait for the main thread.
@NATIVE_CALLS
@both_counts
def test_forgotten_windows_are_freed_on_the_main_thread(tmp_path, fake_ui, schedulers):
    body = """def forget(n: Int) -> Result[Int]
  for id in 1..20
    window_of(image(n * 20 + id))
    GC.start()
  end
  return ok(n)
end

def main() -> Void
  start_loop("loop")
  Task.map([0, 1, 2], 3, 60000, &forget)
  until_freed(60)
  GC.start()
  puts([windows_freed(), windows_freed_right()])
end
"""
    assert_in_each_young_mode(tmp_path, fake_ui, body, schedulers, "[60, 60]\n")


WAKER = """extern module "LIBRARY"
  def keep_waker(waker: Native.Waker, n: Int) -> Void
  main def keep_waker_there(waker: Native.Waker, n: Int) -> Void
  def drop_waker() -> Void
  def notify() -> Void
  main def notify_there() -> Void
  ## TIMES events from a thread of the module (0: until the process ends), after 1 ms when it is slow.
  def notify_from_thread(times: Int, slow: Bool) -> Void
  def take_events() -> Int
  def see() -> Void
  def times_seen() -> Int
end

"""


# A wake is kept while nobody waits, many as one; it wakes every waiter; a timeout loses none.
@NATIVE_CALLS
@both_counts
def test_a_wake_of_a_waker_ends_the_waits(tmp_path, fake_ui, schedulers):
    body = """def waiter(waker: Native.Waker) -> Result[Void]
  return waker.wait(20_000)
end

def main() -> Void
  waker = Native.waker()
  puts(waker.wait(1))
  keep_waker(waker, 0)
  notify()
  notify()
  notify_there()
  puts(waker.wait(20_000))
  puts(take_events())
  for ms in [1, 0, -1]
    puts(waker.wait(ms))
  end
  keep_waker_there(waker, 0)
  waits = [Task.spawn(&waiter, waker), Task.spawn(&waiter, waker), Task.spawn(&waiter, waker)]
  huge = Task.spawn(-> { waker.wait(9_223_372_036_854_775_807) })
  Task.sleep(50)
  notify_there()
  for one in waits
    puts(Task.await(one))
  end
  puts(Task.await(huge))
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers, module=WAKER)
    late = 'error("native: timed out", kind: "native.timeout")'
    bad = 'error("native: timeout must be positive milliseconds", kind: "argument")'
    assert (result.code, result.stderr) == (0, "")
    assert result.stdout.splitlines() == [late, "ok()", "3", late, bad, bad] + ["ok()"] * 4


# Each wait ends by its wake, or leaves it to the next wait: against a timeout, a cancel and the start of the wait.
@NATIVE_CALLS
@both_counts
def test_a_wake_in_a_race_is_not_lost(tmp_path, fake_ui, schedulers):
    body = """def wait_and_see(waker: Native.Waker) -> Result[Void]
  ended = waker.wait(20_000)
  if ended.ok?
    see()
  end
  return ended
end

def main() -> Void
  waker = Native.waker()
  keep_waker(waker, 0)
  for _k in 0...300
    notify_from_thread(1, true)
    if !waker.wait(1).ok?
      waker.wait(20_000).unwrap!
    end
  end
  cancelled = 0
  seen = 0
  for k in 0...300
    waiting = Task.spawn(&wait_and_see, waker)
    if k % 3 != 0
      Task.sleep(1)
    end
    notify()
    Task.cancel(waiting)
    _ended = Task.await(waiting)
    if times_seen() == seen
      cancelled += 1
      waker.wait(20_000).unwrap!
    end
    seen = times_seen()
  end
  puts(waker.wait(20).ok?)
  take_events()
  for _k in 0...4
    notify_from_thread(5_000, false)
  end
  taken = 0
  while taken < 20_000
    waker.wait(20_000).unwrap!
    taken += take_events()
  end
  puts(cancelled > 0)
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers, module=WAKER)
    assert (result.code, result.stdout, result.stderr) == (0, "false\ntrue\n", "")


# Threads of the module that never stop wake a waiting task while the run ends.
@NATIVE_CALLS
@both_counts
def test_wakes_go_on_while_the_run_ends(tmp_path, fake_ui, schedulers):
    body = """def main() -> Void
  waker = Native.waker()
  keep_waker(waker, 0)
  for _k in 0...2
    notify_from_thread(0, true)
  end
  Task.spawn do
    while true
      waker.wait(20_000).unwrap!
    end
  end
  Task.sleep(5)
  puts("done")
end
"""
    for _ in range(5):
        result = run_ui(tmp_path, fake_ui, body, schedulers, module=WAKER)
        assert (result.code, result.stdout, result.stderr) == (0, "done\n", "")


# C keeps a waker that no value reaches any more. It ends no wait but its own, so a task that waits for something else
# is still in a deadlock.
@NATIVE_CALLS
@both_counts
def test_a_waker_that_only_c_holds(tmp_path, fake_ui, schedulers):
    body = """def keep(n: Int) -> Void
  keep_waker(Native.waker(), n)
end

def main() -> Void
  for k in 0...200
    keep(k)
    if k % 20 == 0
      GC.start()
    end
    notify_from_thread(3, true)
    notify()
  end
  drop_waker()
  keep(0)
  puts("kept")
  lock = Native.mutex()
  puts(lock.synchronize do Task.await(Task.spawn(-> { lock.synchronize do 1 end })) end)
end
"""
    result = run_ui(tmp_path, fake_ui, body, schedulers, module=WAKER)
    assert (diagnostic(result, 1)[0], result.stdout) == ("RUNTIME-INTERNAL", "kept\n")
    assert "nothing can wake them" in result.stderr
