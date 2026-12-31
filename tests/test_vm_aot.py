"""The VM with a library of kernels (vm/aot.h): a run gives what it gives as bytecode, and ends as soon.

The library is beside the .agcb file, where `agentica run` looks for it. tests/test_aot.py has the kernels alone, and
tests/test_cli_aot.py the commands that build the library.
"""
import itertools
import re
import shutil
import signal
import time
from concurrent.futures import ThreadPoolExecutor

import pytest

from tests.agentica_test import (TARGET_OS, WINDOWS, compile_agc, host_only, run, scaled, start_vm, tool, vm_command,
                                 vm_environment)
from tests.aot_support import GIVES_UP, SUFFIX, VERSION, Library, compile_translator, many_locals, program


class Runs(Library):
    """Runs of one program with its library and without it."""

    logs = itertools.count()

    def beside(self, library):
        """A copy of the program with `library`, a file or a folder, in place of its own."""
        folder = self.bytecode.parent / ("other-%d" % next(self.logs))
        folder.mkdir()
        copy = folder / self.bytecode.name
        shutil.copy(self.bytecode, copy)
        target = folder / (copy.name + SUFFIX)
        if library.is_dir():
            target.mkdir()
        else:
            shutil.copy(library, target)
        return copy

    def vm(self, *args, flags=(), stops=None, library=None, trace="aot", shell="", env=None):
        """One run with a library, and the counters of its trace ({} when it entered no kernel)."""
        bytecode = self.beside(library) if library else self.bytecode
        log = self.bytecode.parent / ("%d.trace" % next(self.logs))
        env = vm_environment({"AGENTICA_VM_TEST_AOT_STOPS": stops, "AGENTICA_VM_TRACE": trace,
                              "AGENTICA_VM_TRACE_FILE": log, **(env or {})})
        wrapper = ["sh", "-c", shell + 'exec "$@"', "sh"] if shell else []
        result = run([*wrapper, *vm_command(), *flags, "--", bytecode, *args], env=env, timeout=scaled(60))
        text = log.read_text(encoding="utf-8")
        log.unlink()
        counters = re.search(r"aot run (.*)", text)
        return result, {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", counters[1] if counters else "")}, text

    def bytecode_only(self, *args, flags=()):
        return run([*vm_command(), "--aot=off", *flags, "--", self.bytecode, *args], env=vm_environment(),
                   timeout=scaled(60))

    def compare(self, cases, taken=True):
        """Each case is (args, flags, stops). Gives the sums of the counters and the errors that the runs ended with."""
        alone = list(dict.fromkeys(case[:2] for case in cases))
        with ThreadPoolExecutor(4) as pool:
            results = dict(zip(alone, pool.map(lambda case: self.bytecode_only(*case[0], flags=case[1]), alone)))
            ran = list(pool.map(lambda case: self.vm(*case[0], flags=case[1], stops=case[2]), cases))
        total, codes = {}, set()
        for case, want, (got, counters, text) in zip(cases, (results[case[:2]] for case in cases), ran, strict=True):
            assert (got.code, got.stdout, got.stderr) == (want.code, want.stdout, want.stderr), case
            assert ("library taken" in text) == taken, text
            codes |= set(re.findall(r"RUNTIME-[A-Z-]+", want.stderr))
            total = {key: total.get(key, 0) + value for key, value in counters.items()}
        return total, codes


@pytest.fixture(scope="module")
def build(tmp_path_factory):
    made = {}
    translator = compile_translator(tmp_path_factory.mktemp("translator"))

    def built(source, edit=("", ""), version=VERSION):
        key = (source, edit, version)
        if key not in made:
            made[key] = Runs(translator, tmp_path_factory.mktemp("aot"), source, tool("cc"), ["-O2"], edit, version)
        return made[key]

    return built


# Each line has the steps so far, so a step that is counted twice or lost shows.
CALLS = [("nested", 40, 100), ("nested", 9, 7), ("callee", 30, 100), ("callee", 9, 5), ("deep", 30), ("deep", 1500),
         ("passes", 30, 100), ("passes", 7, 5), ("ticks", 60, 1), ("even?", 3000, 0), ("odd?", 61, 0),
         ("fails_last", 6, 0), ("fails_here", 7, 0), ("fails_there", 6, 0), ("enters_circle", 40), ("simple", 5000)]


def calls_main(calls):
    lines = ["  dive(System.args()[1].to_i.unwrap!, System.args()[0].to_i.unwrap!)"]
    dive = ["def dive(n: Int, which: Int) -> Void", "  IO.flush()", "  if n > 0", "    dive(n - 1, which)", '    puts("back #{n}")', "    return", "  end", "", "  for _ in 0...3", "    case which"]
    dive += ["      %d -> puts(%s(%s))" % (at, name, ", ".join(map(str, args))) for at, (name, *args) in enumerate(calls)]
    dive += ["      _ -> puts(0)", "    end", "    puts(System.Profile.steps())", "  end", "end", ""]
    return "\n".join(dive) + "\n", "\n".join(lines) + "\n"


def with_main(source, helpers, main):
    head, _, _ = source.rpartition("def main() -> Void")
    return "%s%s\ndef main() -> Void\n%send\n" % (head, helpers, main)


@pytest.fixture(scope="module")
def calls(build):
    return build(with_main(GIVES_UP, *calls_main(CALLS)))


def args_of(name, dive=0):
    return [(str(at), str(dive)) for at, call in enumerate(CALLS) if name in ("", call[0])]


@pytest.mark.parametrize("jit", ["on", "off", "always"])
@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_a_run_gives_what_it_gives_as_bytecode(calls, jit, schedulers):
    flags = ("--jit", jit, "--schedulers", schedulers)
    total, codes = calls.compare([(args, flags, stops) for args in args_of("") + args_of("callee", 300)
                                  for stops in [None, 0, 1, 2, 7]])
    assert codes == {"RUNTIME-DIVISION-BY-ZERO"}
    assert total["entries"] > 1000 and total["passes"] > 1000 and total["give_ups"] > 1000, total


def test_the_step_budget_ends_a_run_at_the_same_step(calls):
    cases = [(args, ("--schedulers", schedulers, "--max-steps", str(steps)), stops)
             for name, schedulers, stops in [("nested", "1", None), ("callee", "4", None), ("passes", "1", 3), ("ticks", "4", 0),
                                             ("fails_here", "1", 0), ("even?", "1", None)]
             for args in args_of(name)[:1] for steps in [*range(40, 700, 23), 2050, 9001, 20000]]
    total, codes = calls.compare(cases)
    assert codes >= {"RUNTIME-STEP-LIMIT", "RUNTIME-DIVISION-BY-ZERO"} and total["give_ups"] > 50, (codes, total)


def test_the_depth_ends_a_run_at_the_same_call(calls):
    cases = [(args, ("--max-depth", str(depth), "--jit", jit, "--schedulers", "4"), stops) for jit in ["on", "off"] for stops in [None, 2]
             for args in args_of("deep") + args_of("callee", 20) for depth in [3, 21, 24, 27, 32, 33, 34, 700, 1501, 1502, 1503]]
    total, codes = calls.compare(cases)
    assert codes >= {"RUNTIME-STACK-OVERFLOW"} and total["entries"] > 100, (codes, total)


@host_only(not TARGET_OS.startswith("linux"), "the stack of the main thread is set with ulimit -s")
# 8192 KiB is the usual limit.
@pytest.mark.parametrize("stack, schedulers, taken", [("1024", "1", False), ("1024", "4", True), ("8192", "1", True),
                                                      ("unlimited", "1", True)])
def test_a_deep_recursion_under_a_small_or_unlimited_stack(build, stack, schedulers, taken):
    main = "  puts(locals(1, 511))\n  puts(locals(2, 3000))\n"
    built = build(program(many_locals(), main=main))
    flags = ("--schedulers", schedulers)
    got, counters, text = built.vm(flags=flags, shell="ulimit -s %s; " % stack)
    want = built.bytecode_only(flags=flags)
    assert (got.code, got.stdout, got.stderr) == (0, want.stdout, "")
    assert ("library taken" in text, "stack of the main thread" in text) == (taken, not taken), text
    assert counters.get("give_ups", 0) == taken


CHAIN = """\
def chain(n: Int, total: Int) -> Int
  return total if n == 0

  chain(n - 1, deep(600) + total)
end
"""
DEEP = """\
def deep(n: Int) -> Int
  return 1 if n <= 0

  deep(n - 1) + 1
end
"""


@pytest.mark.parametrize("jit", ["always", "on", "off"])
def test_a_kernel_that_gives_up_is_left_to_the_bytecode_and_the_jit(build, jit):
    main = "  for _ in 0...20\n    puts(chain(9, 0) + deep(100))\n  end\n"
    got, counters, text = build(program(CHAIN, DEEP, main=main)).vm(flags=("--jit", jit), trace="aot,jit")
    assert (got.code, got.stdout) == (0, "5510\n" * 20)
    # One for chain, with the deep that is inside its kernel, and one for the kernel of deep itself.
    assert (counters["entries"], counters["give_ups"]) == (2, 2), counters
    if jit == "always":
        assert "compile function=chain" in text and "compile function=deep" in text, text


# Every second task goes deeper than a kernel can, while the others are in the same kernel or stopped at its pass.
@pytest.mark.parametrize("jit", ["always", "on", "off"])
def test_a_kernel_is_dropped_while_other_tasks_are_in_it(build, jit):
    built = build(program(DEEP, """\
def mixed(n: Int, d: Int) -> Int
  total = 0
  for i in 0...n
    Task.pass()
    total += deep(d + i % 2)
  end

  total
end
""", main="  puts(Task.map((0...64).to_a, 64, 60000) do |k| ok(mixed(200, 10 + k % 2 * 600)) end)\n"))
    flags = ("--schedulers", "4", "--jit", jit)
    got, counters, text = built.vm(flags=flags, trace="aot,jit")
    want = "[%s]\n" % ", ".join(["ok(2300)", "ok(122300)"] * 32)
    assert (got.code, got.stdout, got.stderr) == (0, want, "")
    assert built.bytecode_only(flags=flags).stdout == want
    assert counters["passes"] > 0 and counters["give_ups"] >= 1, counters
    if jit == "always":
        assert "compile function=mixed" in text, text


# before_tail tail-calls a function that has JIT code and no kernel, so its frame ends in compiled code.
@pytest.mark.parametrize("jit", ["always", "on", "off"])
def test_the_other_kernels_stay_after_one_gives_up(build, jit):
    built = build("""\
@Native(pure)
def busy(n: Int) -> Int
  total = 0
  for i in 0...n
    total = (total + i) % 1000
  end

  total
end

@Native(pure)
def before_tail(n: Int) -> Int
  return n if n <= 0

  falls(n, 0)
end

def falls(n: Int, sum: Int) -> Int
  for i in 0...3
    sum = (sum + i) % 7
  end
  return sum if n <= 0

  falls(n - 1, sum) + 1
end

def rounds(n: Int) -> Int
  total = 0
  for i in 0...n
    total += busy(100 + i % 3) + before_tail(3)
  end

  total
end

def main() -> Void
  puts(rounds(300) + before_tail(2000))
  puts(rounds(50))
end
""")
    flags = ("--jit", jit)
    got, counters, _ = built.vm(flags=flags)
    assert (got.code, got.stdout) == (0, built.bytecode_only(flags=flags).stdout)
    assert (counters["entries"], counters["give_ups"]) == (300 + 300 + 1 + 50, 1), counters


# spin never passes; step_by gives turns.
SPINS = """\
def spin(n: Int) -> Int
  total = n
  while total >= 0
    total = (total * 3 + 1) % 1000
  end

  total
end
"""
STEP_BY = """\
def step_by(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i % 7
    if i % 500 == 0
      Task.pass()
    end
  end

  total
end
"""
BUSY = """\
def busy(n: Int) -> Int
  total = 0
  for i in 0...n
    total = (total + i) % 1000
  end

  total
end
"""


# rounds calls busy, whose loop does n turns, k times, and gives the steps that this took.
ROUNDS = """\
def rounds(k: Int, n: Int) -> Int
  before = System.Profile.steps()
  total = 0
  for _ in 0...k
    total += busy(n)
  end

  total + System.Profile.steps() - before
end

def in_tasks(k: Int, n: Int) -> List[Result[Int]] = Task.map([k, k], 2, 60000) do |each| ok(rounds(each, n)) end
"""
TINY, LARGE = "  puts(in_tasks(40000, 1))\n", "  puts(in_tasks(60, 20000))\n"
FEW = "kernel dropped function=busy "


@pytest.mark.parametrize("schedulers", ["1", "4"])
@pytest.mark.parametrize("jit", ["on", "always", "off"])
def test_a_function_of_few_steps_goes_back_to_the_jit(build, schedulers, jit):
    built = build(with_main(program(BUSY), ROUNDS, TINY * 2))
    flags = ("--schedulers", schedulers, "--jit", jit)
    got, counters, text = built.vm(flags=flags, trace="aot,jit")
    assert (got.code, got.stdout, got.stderr) == (0, built.bytecode_only(flags=flags).stdout, "")
    assert ("compile function=busy " in text) == (jit != "off"), text
    if jit == "off":
        assert (counters["entries"], text.count(FEW)) == (160_000, 0), counters
    else:
        # Each scheduler counts on its own up to the limit.
        assert 20_000 < counters["entries"] < 120_000 and text.count(FEW) == 1, (counters, text)
    assert counters["give_ups"] == 0


# Alone the small calls are enough to lose the kernel.
@pytest.mark.parametrize("main, entries", [("  puts(in_tasks(8000, 1))\n" + LARGE + TINY, 96_120),
                                           (LARGE + TINY, 80_120), ("  puts(rounds(60000, 20))\n", 60_000)],
                         ids=["grows", "large first", "medium"])
@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_a_function_with_work_keeps_its_kernel(build, schedulers, main, entries):
    built = build(with_main(program(BUSY), ROUNDS, main))
    flags = ("--schedulers", schedulers)
    got, counters, text = built.vm(flags=flags)
    assert (got.code, got.stdout, got.stderr) == (0, built.bytecode_only(flags=flags).stdout, "")
    assert (counters["entries"], FEW in text) == (entries, False), counters


# `on` compiles a recursion only for a compiled caller: the loop of from_a_loop is one, the block given to map is not
# (it must stay below AGC_JIT_BLOCK_SIZE), and neither is report, which a builtin keeps out and whose frame fib takes.
@pytest.mark.parametrize("called, dropped", [("(0...200000).to_a.map { |n| fib(2 + n % 2) }.sum", False),
                                             ("from_a_loop(200000)", True), ("driver(200000)", False)],
                         ids=["interpreted", "compiled", "tail call"])
def test_a_recursion_goes_back_to_the_jit_only_from_a_compiled_caller(build, called, dropped):
    built = build(with_main(program("""\
def fib(n: Int) -> Int
  return n if n < 2

  fib(n - 1) + fib(n - 2)
end
"""), """\
def from_a_loop(k: Int) -> Int
  before = System.Profile.steps()
  total = 0
  for n in 0...k
    total += fib(2 + n %% 2)
  end

  total + System.Profile.steps() - before
end

def report(n: Int) -> Int
  return 0 if System.Profile.steps() < 0

  fib(n)
end

def driver(k: Int) -> Int
  before = System.Profile.steps()
  total = 0
  for n in 0...k
%s    total += report(2 + n %% 2)
  end

  total + System.Profile.steps() - before
end
""" % ("    total = (total + n) % 1000\n" * 40), "  puts(from_a_loop(1000))\n  puts(driver(1000))\n  puts(%s)\n  puts(System.Profile.steps())\n" % called))
    flags = ("--schedulers", "1", "--jit", "on")
    got, counters, text = built.vm(flags=flags, trace="aot,jit")
    assert (got.code, got.stdout, got.stderr) == (0, built.bytecode_only(flags=flags).stdout, "")
    assert "compile function=from_a_loop " in text, text
    assert ("kernel dropped function=fib " in text, "compile function=fib " in text) == (dropped, dropped), text
    assert "compile function=driver " in text and "compile function=report " not in text, text
    assert (counters["entries"] < 202_000) == dropped, counters


def test_the_turns_of_a_function_that_passes_do_not_count_as_entries(build):
    built = build(with_main(program("""\
def gives_way(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i % 7
    Task.pass()
  end

  total
end
"""), "", "  puts(gives_way(50000))\n"))
    got, counters, text = built.vm(flags=("--schedulers", "1"))
    assert (got.code, got.stdout) == (0, built.bytecode_only().stdout)
    assert (counters["passes"], "kernel dropped" in text) == (50_000, False), counters


SOON = scaled(200)


def spinning(main):
    """main with a kernel running in another task, which spins since SOON milliseconds."""
    return with_main(program(SPINS), "", """\
  starts: Channel[Int] = Channel.new(1)
  Task.spawn do
    _ = Channel.send(starts, 1, 1000)
    spin(1)
  end
  _ = Channel.recv(starts, 10000)
  Task.sleep(%d)
""" % SOON + main)


FOUR = ("--schedulers", "4")
ENDS = {
    "main ends": (spinning("  return\n"), FOUR, 0, ""),
    # Each spinner that lives on would hold one of the two schedulers.
    "cancel": (with_main(program(SPINS), "", """\
  for n in 0...4
    spinner = Task.spawn do spin(n) end
    Task.sleep(%d)
    Task.cancel(spinner)
    puts("cancelled #{n}")
  end
""" % SOON), ("--schedulers", "2"), 0, ""),
    "timeout": (with_main(program(SPINS), "", '  puts(Task.map([1, 2, 3, 4, 5, 6], 3, %d) do |n| ok(spin(n)) end)\n' % (2 * SOON)), FOUR, 0, ""),
    "crash of a linked task": (with_main(program(SPINS), "", """\
  Task.spawn_link do
    Task.sleep(%d)
    puts(1 / System.args().size)
  end
  puts(spin(1))
""" % SOON), FOUR, 1, "RUNTIME-DIVISION-BY-ZERO"),
    "steps of another task": (spinning("  Task.sleep(20000)\n"), (*FOUR, "--max-steps", "30000000"), 1, "RUNTIME-STEP-LIMIT"),
    "failure of another task": (spinning('  puts([1][System.args().size + 5])\n'), FOUR, 1, "RUNTIME-"),
}


@pytest.mark.parametrize("name", ENDS)
def test_a_kernel_that_never_passes_ends_with_what_ends_it(build, name):
    source, flags, code, error = ENDS[name]
    built = build(source)
    start = time.monotonic()
    got, counters, _ = built.vm(flags=flags)
    took = time.monotonic() - start
    assert (got.code, error in got.stderr) == (code, True), got
    assert counters["give_ups"] >= 1 and took < scaled(5), (counters, took)
    if code == 0:
        assert got.stdout == built.bytecode_only(flags=flags).stdout


@host_only(WINDOWS, "a POSIX signal")
@pytest.mark.parametrize("schedulers", ["1", "4"])
@pytest.mark.parametrize("times", [1, 2])
def test_sigint_ends_a_kernel_that_never_passes(build, tmp_path, schedulers, times):
    built = build(with_main(program(SPINS), "", '  puts("ready")\n  IO.flush()\n  puts(spin(1))\n'))
    log = tmp_path / "trace"
    vm = start_vm(built.bytecode, flags=("--schedulers", schedulers), env={
        "AGENTICA_VM_TRACE": "aot", "AGENTICA_VM_TRACE_FILE": log})
    try:
        assert vm.next_line() == "ready"
        time.sleep(SOON / 1000)
        start = time.monotonic()
        for _ in range(times):
            vm.process.send_signal(signal.SIGINT)
        assert vm.process.wait(scaled(10)) == -signal.SIGINT
        assert time.monotonic() - start < scaled(3)
        assert "aot run entries=1 " in log.read_text(encoding="utf-8")
    finally:
        vm.stop()


def test_a_ticker_runs_beside_a_kernel_that_passes(build):
    built = build(with_main(program(STEP_BY), "", """\
  ticker = Task.spawn do
    for n in 1..5
      Task.sleep(2)
      puts("tick #{n}")
    end
  end
  puts(step_by(20_000_000))
  Task.await(ticker)
"""))
    got, counters, _ = built.vm(flags=("--schedulers", "1"))
    lines = got.stdout.splitlines()
    assert lines[:5] == ["tick %d" % n for n in range(1, 6)] and len(lines) == 6, got
    assert counters["passes"] == 40_000 and counters["give_ups"] == 0


def test_the_steps_of_a_kernel_end_the_turn_that_called_it(build):
    built = build(with_main(program(BUSY), "", """\
  other = Task.spawn do
    for _ in 0...8
      puts("other #{busy(3000)}")
    end
  end
  for _ in 0...8
    puts("main #{busy(3000)}")
  end
  Task.await(other)
"""))
    got, counters, _ = built.vm(flags=("--schedulers", "1"))
    assert got.stdout == built.bytecode_only(flags=("--schedulers", "1")).stdout == "main 500\nother 500\n" * 8
    assert counters["entries"] == 16


SEARCH = program("""\
def last(data: Bytes, rounds: Int) -> Int
  at = 0
  for _ in 0...rounds
    at = data.index(10).unwrap!
  end

  at
end
""", main="""\
  data = ("a" * 64000 + "\\n").bytes
  total = 0
  for _ in 0...30
    total += last(data, 3)
  end
  puts(total)
""")


def test_a_kernel_charges_its_turn_for_the_bytes_that_it_reads(build):
    built = build(SEARCH)
    turns = {}
    for mode in ["on", "off"]:
        got, counters, text = built.vm(flags=("--schedulers", "1", "--aot=" + mode), trace="aot,sched")
        assert (got.code, got.stdout) == (0, "1920000\n")
        turns[mode] = [int(cost) for cost in re.findall(r"sched turn task=\d+ steps=\d+ cost=(\d+)", text)]
        assert counters.get("entries", 0) == (30 if mode == "on" else 0) and counters.get("give_ups", 0) == 0
    # 90 searches of 1,000 units. A kernel does its three in one turn, and the next step ends it.
    assert sum(turns["on"]) == sum(turns["off"]) and len(turns["on"]) >= 25, turns


GIVES_UP_LATE = program("""\
def digit(data: Bytes) -> Int
  while true
    at = data.index(10).unwrap!
    return data.to_i(at, 1).unwrap!
  end

  0
end
""", main="""\
  data = ("a" * 200000 + "\\n").bytes
  Task.pass()
  puts(digit(data))
""")


def test_a_search_before_a_give_up_ends_its_turn(build):
    got, counters, text = build(GIVES_UP_LATE).vm(flags=("--schedulers", "1"), trace="aot,sched")
    assert got.code == 1 and "RUNTIME-UNWRAP-ERROR" in got.stderr and counters["give_ups"] == 1
    turns = [(int(steps), int(cost)) for steps, cost in re.findall(r"sched turn task=\d+ steps=(\d+) cost=(\d+)", text)]
    # The search costs 3,125 units, more than a turn has: once in the kernel, again in the bytecode, then the failure.
    assert [cost for _, cost in turns[-3:]] == [3125, 3125, 0] and all(steps > 0 for steps, _ in turns[-3:]), turns


# The registers below a kernel's frame hold lists, which the collections that the others start must keep.
LISTS = """\
  sums = Task.map((0...8).to_a, 8, 60000) do |seed|
    words = ["seed #{seed}"]
    for round in 0...40
      words = words.append("word #{round} #{busy(3000) + step_by(1200)}")
      junk = (0...200).to_a.map { |n| "junk #{n} #{seed}" }
      words = words.append(junk[round])
    end
    ok(words.join(",").size + busy(words.size))
  end
  puts(sums)
"""


@pytest.mark.parametrize("stops", [None, 0, 3])
def test_tasks_that_collect_and_move_beside_kernels_keep_their_values(build, stops):
    built = build(with_main(program(BUSY, STEP_BY), "", LISTS))
    for young in ["off", "all"]:
        got, counters, _ = built.vm(flags=("--schedulers", "4"), stops=stops, env={"AGENTICA_GC_YOUNG": young})
        assert (got.code, got.stdout, got.stderr) == (0, built.bytecode_only().stdout, "")
        assert counters["entries"] >= 640 and (stops == 3 or counters["passes"] >= 900), counters


# Each task makes its lists and Bytes once, in the turn that starts its first walk, and another task collects at every
# turn. A task has young values only after 32 KiB of others, here `text`. On more schedulers the other task may collect
# only after all the walks: so a task walks until it saw a collection, and once more, and moves at a pass of that walk.
WALKS = program("""\
def walk(xs: List[Int], ys: List[Float], data: Bytes) -> Float
  total = 0.0
  for x in xs
    before = ys[x]
    if x % 5 == 0
      Task.pass()
    end

    total += before + ys.at(x) + data[x].to_f + xs[xs.size - 1 - x].to_f
  end

  total
end
""", main="""\
  GC.start()
  collects = GC.stat.count > 0
  collector = Task.spawn do
    while true
      GC.start()
      Task.pass()
    end
  end
  sums = Task.map((0...40).to_a, 8, 60000) do |seed|
    ints = (0...200 + seed).to_a.map { |n| n }
    floats = ints.map { |n| n.to_f * 0.5 }
    text = (0...800).to_a.map { |n| "the item with the number #{n}" }.join(",").slice(0, 300)
    Task.pass()
    xs = ints.reverse
    ys = floats.reverse
    data = text.bytes
    before = GC.stat.count
    first = walk(xs, ys, data)
    same = true
    walks = 1
    seen = false
    while walks < 10 or (collects and !seen)
      seen = GC.stat.count > before
      same = walk(xs, ys, data) == first and same
      walks += 1
    end
    ok("#{first} #{same}")
  end
  Task.cancel(collector)
  puts(sums)
""")


@pytest.mark.parametrize("schedulers", ["1", "4"])
@pytest.mark.parametrize("stops", [None, 0])
def test_lists_and_bytes_that_move_at_a_pass_are_read_where_they_are(build, schedulers, stops):
    built = build(WALKS)
    flags = ("--schedulers", schedulers)
    got, counters, text = built.vm(flags=flags, stops=stops, trace="aot,gc")
    assert (got.code, got.stdout, got.stderr) == (0, built.bytecode_only(flags=flags).stdout, "")
    assert counters["entries"] >= 400 + counters["passes"] and counters["passes"] > 16_000, counters
    assert counters["give_ups"] == 0, counters
    # A build without the collector (the sanitizers) moves nothing here. Without the walks no task moves more than 2 values
    # at once.
    if "no libgc" not in run([*vm_command(), "--version"], env=vm_environment()).stdout:
        moved = set(re.findall(r"evacuate task=(\d+) copied=\d\d", text))
        assert len(moved) == 40, text[-2000:]


EXTERN = """\
extern "libc.so.6"
  callback Cmp(a: C.Pointer, b: C.Pointer) -> C.Int32
  def qsort(base: C.Pointer, n: C.Long, size: C.Long, cmp: Cmp) -> Void
end

"""
CALLBACK = with_main(program(EXTERN + BUSY), """\
def by_value(a: C.Pointer, b: C.Pointer) -> Int
  Native.get_int32(a, 0) - Native.get_int32(b, 0) + busy(1000) - busy(1000)
end
""", """\
  buf = Native.memory_pointer(4 * 8)
  for i in 0...8
    Native.put_int32(buf, i * 4, i * 7 % 11)
  end
  qsort(buf, 8, 4, Native.callback(Cmp, &by_value))
  puts((0...8).to_a.map { |i| Native.get_int32(buf, i * 4) })
""")


@host_only(not TARGET_OS.startswith("linux"), "the program names the C library by glibc's file, libc.so.6")
def test_no_kernel_runs_in_a_callback_from_c(build):
    got, counters, text = build(CALLBACK).vm()
    assert (got.code, got.stdout, got.stderr) == (0, "[0, 2, 3, 5, 6, 7, 9, 10]\n", "")
    assert "library taken" in text and not counters


def test_coverage_and_denied_native_code_run_the_bytecode(build, tmp_path):
    built = build(with_main(program(BUSY), "", "  puts(busy(5000))\n"))
    covered, counters, text = built.vm(flags=("--coverage", tmp_path / "out.lcov"), env={"AGENTICA_SCHEDULERS": 4})
    assert covered.stdout == "500\n" and not counters and "library taken" in text, text
    assert re.search(r"^DA:\d+,5000$", (tmp_path / "out.lcov").read_text(encoding="utf-8"), re.M)
    for flag in ["--deny-native", "--sandbox"]:
        denied, counters, text = built.vm(flags=(flag,))
        assert denied.stdout == "500\n" and not counters and "native code is denied" in text


def test_a_library_that_does_not_fit_is_refused_and_the_program_runs(build, tmp_path):
    source = with_main(program(BUSY), "", "  puts(busy(5000))\n")
    good = build(source)
    row = re.search(r"0, 1, (\d+), (\d+), points0, 1, enter0", (good.bytecode.parent / "program.c").read_text())
    registers, instructions = row.groups()

    def table(new):
        return build(source, edit=(row[0], new)).library

    whole = good.library.read_bytes()
    files = {"text": b"not a library", "empty": b"", **{"cut-%d" % size: whole[:size] for size in
             ([] if WINDOWS else [3, 40, 100, len(whole) // 4, len(whole) // 2, len(whole) * 3 // 4])}}
    for name, content in files.items():
        (tmp_path / name).write_bytes(content)
    (tmp_path / "folder").mkdir()
    refused = [
        ("of contract 3 ", build(source, edit=("  AGC_AOT_VERSION, sizeof", "  3, sizeof")).library),
        ("values of 8 bytes", build(source, edit=("AGC_AOT_VERSION, sizeof(agc_aot_value)", "AGC_AOT_VERSION, 8")).library),
        ("another program", build(source, version="0.0.1").library),
        ("not of function 0 ", table("0, 2, %s, %s, points0, 1, enter0" % (registers, instructions))),
        ("not of function 1 ", table("1, 1, %s, %s, points0, 1, enter0" % (registers, instructions))),
        ("not of function 99 ", table("99, 1, %s, %s, points0, 1, enter0" % (registers, instructions))),
        ("not of function 0 ", table("0, 1, 127, %s, points0, 1, enter0" % instructions)),
        ("not of function 0 ", table("0, 1, %s, 999, points0, 1, enter0" % registers)),
        ("not of function 0 ", table("0, 1, %s, %s, points0, 0, enter0" % (registers, instructions))),
        ("not of function 0 ", table("0, 1, %s, %s, points0, 1, 0 ? enter0 : 0" % (registers, instructions))),
        ("agentica_aot", build(source, edit=("agc_aot_library agentica_aot =", "agc_aot_library other_name =")).library),
        ("agentica_aot_fill", build(source, edit=("agentica_aot_fill", "other_name")).library),
        ("4294967295 kernels", build(source, edit=("sizeof(agc_aot_value), 1,", "sizeof(agc_aot_value), UINT32_MAX,")).library),
        ("", tmp_path / "folder"), *(("", tmp_path / name) for name in files)]
    for reason, library in refused:
        got, counters, log = good.vm(library=library)
        assert (got.code, got.stdout, got.stderr, counters) == (0, "500\n", "", {}), (reason, library.name, got)
        why = re.search(r'aot library refused why="?(.+)', log)
        assert why and reason in why[1], (reason, library, log)
