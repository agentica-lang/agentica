"""The C of compiler/aot, built and run against the interpreter (vm/tests/aot_test.c says how a case runs).

Each case gives the same result, or the same error with its place and stack, and the same number of steps, wherever the
kernel polls, passes or gives up. tests/test_frontend_aot.py has the text of the C.
"""
import collections
import itertools
import platform
import random
import re
import struct
from importlib.util import find_spec
from pathlib import Path

import pytest

from tests.agentica_test import ROOT, SLOW, compile_agc, require, run, tool
from tests.frontend_support import PytestStageCase, pytest_stage_fixtures

require(find_spec("hypothesis") is not None, "hypothesis is required (poetry install --only test --no-root)")

from hypothesis import given, settings, strategies as st  # noqa: E402

VERSION = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
DRIVER = ROOT / "build" / "vm" / "release" / "aot-test"
FLAGS = ["-std=c11", "-ffp-contract=off", "-fvisibility=hidden", "-fPIC", "-shared", "-Wall", "-Wextra", "-Werror"]
TRAP = ["-fsanitize=undefined", "-fsanitize-undefined-trap-on-error"]
LEAST, MOST = -2**63, 2**63 - 1
INTS = [LEAST, LEAST + 1, -3037000500, -7, -2, -1, 0, 1, 2, 7, 63, 2**53 + 1, MOST - 1, MOST]
FLOATS = [0.0, -0.0, 1.0, -1.5, 0.1, 1e308, -1e308, 5e-324, float("inf"), float("-inf"), float("nan")]

Ran = collections.namedtuple("Ran", "outcome steps passes polls gave_up pc bytecode c_stack")


class AotStage(PytestStageCase):
    ENTRY = "aot/aot.agc"
    STDLIB = True


_aot_stage_class, stage = pytest_stage_fixtures(AotStage, pytest)


@pytest.fixture(scope="module")
def build(stage_class, tmp_path_factory):
    require(DRIVER.is_file(), "the C driver is not built: run make build/vm/release/aot-test")
    # The driver has the interpreter in it.
    sources = [ROOT / "vm" / "tests" / "aot_test.c", *(ROOT / "vm").glob("*.[ch]"), *(ROOT / "vm" / "jit").glob("*.[ch]")]
    require(DRIVER.stat().st_mtime >= max(path.stat().st_mtime for path in sources),
            "the C driver is older than its sources: run make build/vm/release/aot-test")
    made = {}

    def built(source, cc="cc", flags=("-O2",), edit=("", ""), version=VERSION):
        key = (source, cc, tuple(flags), edit, version)
        if key not in made:
            made[key] = Program(stage_class(), tmp_path_factory.mktemp("aot"), source, tool(cc), flags, edit, version)
        return made[key]

    return built


class Program:
    """The bytecode of a program and the library of its kernels, with `edit` (old, new) made in the C."""

    def __init__(self, stage, folder, source, cc, flags, edit, version):
        path = folder / "program.agc"
        path.write_text(source, encoding="utf-8")
        output = stage.run_sections([str(path)], "--stdlib=%s" % (ROOT / "stdlib"), "--version=%s" % version, "--c",
                                    cwd=ROOT)[str(path)]
        assert "#define AGC_AOT_GENERATED" in output, output
        self.entered = {name: int(index) for index, name in re.findall(r'^entered fn(\d+) "(.*)"$', output, re.M)}
        text = output[output.index("#define"):]
        assert edit[0] in text, text
        (folder / "program.c").write_text(text.replace(*edit), encoding="utf-8")
        self.bytecode = compile_agc(path, folder / "program.agcb")
        self.library = folder / "program.so"
        made = run([cc, *FLAGS, *flags, "-I", ROOT / "vm", "-o", self.library, folder / "program.c"])
        assert made.code == 0, made.stderr

    def lines(self, cases):
        text = "".join(case_line(self.entered, *case) for case in cases)
        result = run([DRIVER, self.bytecode, self.library], stdin=text.encode())
        assert result.code == 0, "%s\nafter %s" % (result.stderr, cases[len(result.stdout.splitlines()) // 2])
        return result.stdout.splitlines()

    def compare(self, cases):
        """Run each case and give what the kernel did; every one must give what the interpreter gives."""
        lines = self.lines(cases)
        assert len(lines) == 2 * len(cases)
        ran = []
        for case, expected, line in zip(cases, lines[::2], lines[1::2]):
            got, _, events = line.partition("; ")
            assert got == expected, "%s: %s" % (case, events)
            outcome, _, steps = got.rpartition(" steps=")
            ran.append(Ran(outcome, int(steps), *(int(part.partition("=")[2]) for part in events.split())))
        return ran


def case(name, *args, budget=10**9, max_depth=10000, window=100000, depth=512, stop=-1, start=0, to=-1):
    """A case: the arguments of the function, and the numbers of aot_case (vm/tests/aot_test.c)."""
    return name, args, (budget, max_depth, window, depth, stop, start, to)


def case_line(entered, name, args, numbers):
    return " ".join(map(str, [entered[name], *numbers, *map(word, args)])) + "\n"


def word(value):
    if isinstance(value, bool):
        return "2:%d" % value
    if isinstance(value, int):
        return "3:%d" % (value % 2**64)
    return "4:%d" % struct.unpack("<Q", struct.pack("<d", value))


def looped(name, params, result, value):
    """A function that gives `value` inside a loop: bytecode enters only those with one."""
    other = {"Int": "0", "Float": "0.0", "Bool": "false", "Int8": "0"}[result]
    return "def %s(%s) -> %s\n  while true\n    return %s\n  end\n\n  %s\nend\n" % (name, params, result, value, other)


def program(*functions):
    return "@Native(pure, file)\n\n" + "\n".join(functions) + "\ndef main() -> Void\n  puts(1)\nend\n"


# (name, parameters, result, expression): each operator over every pair of the edge values.
OPERATORS = [("%s%d" % (kind.lower(), at), "a: %s, b: %s" % (left, right), result, form % operator)
             for kind, left, right, result, form, operators in [
                 ("Int", "Int", "Int", "Int", "a %s b", "+ - * / %"),
                 ("Float", "Float", "Float", "Float", "a %s b", "+ - * /"),
                 ("Mixed", "Int", "Float", "Float", "a.to_f %s b", "+ - * /"),
                 ("CompareI", "Int", "Int", "Bool", "a %s b", "< <= > >= == !="),
                 ("CompareF", "Float", "Float", "Bool", "a %s b", "< <= > >= == !=")]
             for at, operator in enumerate(operators.split())]
OPERATORS += [("negative", "a: Int, b: Int", "Int", "-a"), ("opposite", "a: Float, b: Float", "Float", "-a"),
              ("order", "a: Int, b: Int", "Bool", "(a > 0 and 1 / b > 0) or (b == 0 and 1 % a == 0)")]
VALUES = {"Int": INTS, "Float": FLOATS}
WARNED = [("gcc", ["-O1"]), ("gcc", ["-O3"]), ("clang", ["-O1"]), ("clang", ["-O3"]), ("gcc", ["-O2", *TRAP])]


@pytest.mark.parametrize("cc, flags", WARNED, ids=[" ".join([cc, *flags[:2]]) for cc, flags in WARNED])
def test_each_operator_gives_what_the_bytecode_gives(build, cc, flags):
    built = build(program(*(looped(*row) for row in OPERATORS)), cc, flags)
    cases = [case(name, *args) for name, params, _, _ in OPERATORS
             for args in itertools.product(*(VALUES[kind] for kind in re.findall(r": (\w+)", params)))]
    ran = built.compare(cases)
    codes = {one.outcome.split()[0] for one in ran if one.gave_up}
    assert codes == {"RUNTIME-INTEGER-OVERFLOW", "RUNTIME-DIVISION-BY-ZERO"}
    # Only an error leaves the C.
    assert all(one.gave_up == one.outcome.startswith("RUNTIME-") for one in ran)


CONTROL = program("""\
def closed(a: Int, b: Int) -> Int
  seen = 0
  for i in a..b
    seen = (seen * 31 + i % 7) % 1000003
    break if seen > 900000
  end

  seen
end
""", """\
def open(a: Int, b: Int) -> Int
  seen = 0
  for i in a...b
    seen = (seen * 31 + i % 7) % 1000003
    next if seen > 500000

    seen += 1
    break if seen % 97 == 5
  end

  seen
end
""", """\
def pick(n: Int, p: Bool) -> Int
  while true
    case n
      1, 2 -> return 10
      -9223372036854775808 -> return 20
      9223372036854775807 -> return 30
      _ -> n = 1
    end

    case p
      true -> return 40
      _ -> return 50
    end
  end

  0
end
""", """\
def float_case(x: Float) -> Int
  while true
    case x
      0.0 -> return 1
      1.0, -1.5 -> return 2
      _ -> return 3
    end
  end

  0
end
""", """\
def narrow(n: Int) -> Int8
  low: Int8 = -128
  high: Int8 = 127
  for i in 0..n
    return high if i > 3 and low < high
  end

  low
end
""")


def test_ranges_cases_and_narrow_integers_give_what_the_bytecode_gives(build):
    near = [LEAST, LEAST + 1, LEAST + 3, -2, 0, 1, 5, MOST - 3, MOST - 1, MOST]
    # A range from one end of Int to the other would run for ever if no break ended it: the budget does.
    cases = [case(name, a, b, budget=20000) for name in ["closed", "open"] for a in near for b in near]
    cases += [case("pick", n, p) for n in INTS for p in [True, False]] + [case("float_case", x) for x in FLOATS]
    cases += [case("narrow", n) for n in range(-1, 6)]
    ran = build(CONTROL).compare(cases)
    assert {one.outcome for one in ran if not one.gave_up} >= {"3:10", "3:20", "3:30", "3:40", "3:50", "3:1", "3:127"}
    assert all(one.outcome.startswith("RUNTIME-STEP-LIMIT") for one in ran if one.gave_up)


SUM = program("""\
def sum(n: Int) -> Int
  total = 0
  i = 0
  while i < n
    total = total + scaled(i)
    i += 1
  end

  total
end
""", """\
def scaled(i: Int) -> Int = i * 3
""", """\
def first(n: Int) -> Int
  n + 1
end
""", """\
def second(n: Int) -> Int
  n + 2
end
""")


def test_a_library_of_another_program_is_not_taken(build, tmp_path):
    cases = case_line(build(SUM).entered, *case("sum", 10)).encode()

    def ran(old, new, library=build(SUM).library):
        assert old in SUM
        path = tmp_path / "other.agc"
        path.write_text(SUM.replace(old, new), encoding="utf-8")
        return run([DRIVER, compile_agc(path, tmp_path / "other.agcb"), library], stdin=cases)

    same = ran("def sum", "# A comment.\ndef sum")
    assert same.code == 0 and same.stdout.count("3:135 ") == 2, same
    first, second = ("def %s(n: Int) -> Int\n  n + %d\nend\n" % row for row in [("first", 1), ("second", 2)])
    changes = [("total + scaled", "total - scaled"), ("i < n", "i <= n"), ("i * 3", "i * 4"), ("total = 0", "total = 1"),
               (first + "\n" + second, second + "\n" + first), ("def first(n: Int)", "def first(n: Int, unused: Int)")]
    # The library of another release: its translator may have a bug that this one does not have.
    old = build(SUM, version=VERSION + "-old").library
    for change in [*changes, ("def sum", "def sum", old)]:
        other = ran(*change)
        assert other.code == 3 and "another program" in other.stderr, (change, other)


GIVES_UP = program("""\
def ratio(a: Int, b: Int) -> Int
  total = 0
  for i in 0...a
    total += i / (b - i)
  end

  total
end
""", """\
def nested(n: Int, bad: Int) -> Int
  total = 0
  for i in 0...n
    for j in 0..i
      total += j * i / (bad - i)
    end
  end

  total
end
""", """\
def callee(n: Int, bad: Int) -> Int
  total = 0
  for i in 0...n
    total += ratio(i, bad) + deep(i % 5)
  end

  total
end
""", """\
def deep(n: Int) -> Int
  return 1 if n <= 0

  deep(n - 1) + 1
end
""", """\
def passes(n: Int, bad: Int) -> Int
  total = 0
  for i in 0...n
    Task.pass()
    for j in 0..i
      total += j * i / (bad - i)
      if j % 3 == 1
        Task.pass()
      end
    end
  end

  total
end
""", """\
def ticks(n: Int, total: Int) -> Int
  return total if n == 0

  Task.pass()
  ticks(n - 1, total % 1000 * 7 + n)
end
""", """\
def even?(n: Int, total: Int) -> Int
  return total if n == 0

  odd?(n - 1, total + 1)
end
""", """\
def odd?(n: Int, total: Int) -> Int
  left = n - 1
  return -total if n == 0

  even?(left, total + 9223372036854775807 / (total + 1) / 1000)
end
""", """\
def fails_last(n: Int, by: Int) -> Int
  return 1 / by if n == 0

  fails_last(n - 1, by)
end
""", """\
def fails_here(n: Int, by: Int) -> Int
  return 1 / by if n == 0

  fails_there(n - 1, by)
end
""", """\
def fails_there(n: Int, by: Int) -> Int
  return 2 / by if n == 0

  fails_here(n - 1, by)
end
""", """\
def enters_circle(n: Int) -> Int
  total = 0
  for i in 0...n
    total += even?(i, 0) % 10
  end

  total
end
""", """\
def simple(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i % 7
  end

  total
end
""", """\
def then_call(n: Int) -> Int
  total = 0
  for i in 0...3
    total += i
  end

  total + simple(n)
end
""", """\
def then_tail(n: Int) -> Int
  total = 0
  for i in 0...3
    total += i
  end

  simple(n + total)
end
""", """\
def only_calls(n: Int) -> Int = simple(n) + 1
""", """\
def ca(n: Int, total: Int) -> Int
  return total if n == 0

  cb(n, total)
end
""", """\
def cb(n: Int, total: Int) -> Int
  for i in 0...n
    total += i % 7
  end

  ca(0, total)
end
""")

CIRCLES = program("""\
def left(n: Int, t: Int, by: Int) -> Int
  return t / by if n <= 0

  for i in 0..n % 5
    t = t * 3 % 1009 + i
  end

  right(n - 1, t + left(n / 3, 1, 1), by)
end
""", """\
def right(n: Int, t: Int, by: Int) -> Int
  return t / by if n <= 0

  left(n - 1, t + 1, by)
end
""", """\
def again() -> Int
  total = 1
  for i in 0...5
    total = total * 2 + i
  end

  until_ten(total % 8)
end
""", """\
def until_ten(n: Int) -> Int
  return n if n > 10

  again()
end
""", """\
def five() -> Int = down(5)
""", """\
def down(n: Int) -> Int
  return n if n > 10

  five()
end
""")


@pytest.mark.parametrize("cc", ["gcc", "clang"])
def test_a_circle_gives_what_the_bytecode_gives_wherever_it_stops(build, cc):
    calls = [(name, n, 5, by) for name in ["left", "right"] for n in [0, 1, 8, 13] for by in [0, 1]]
    # These two never end: the budget does it.
    calls += [("again",), ("five",), ("until_ten", 3), ("until_ten", 11), ("down", 3), ("down", 11)]
    cases = [case(*call, window=window, stop=stop, budget=700)
             for call in calls for window in [1, 7, 40] for stop in range(-1, 60)]
    ran = build(CIRCLES, cc, ["-O1"]).compare(cases)
    points = collections.defaultdict(set)
    for one, (name, *_) in zip(ran, cases):
        if one.gave_up:
            points[name].add(one.pc)
    least = {"left": 2, "right": 1, "again": 2, "until_ten": 1, "five": 1, "down": 1}
    assert {name: len(seen) for name, seen in points.items()} == least, dict(points)
    assert any("DIVISION" in one.outcome and "tail=1" in one.outcome and one.bytecode < 10 for one in ran)


def test_a_kernel_that_gives_up_leaves_a_state_that_the_bytecode_goes_on_from(build):
    calls = [("nested", 9, 100), ("nested", 9, 7), ("callee", 9, 100), ("callee", 9, 5), ("passes", 7, 100),
             ("passes", 7, 5), ("ticks", 9, 1), ("ticks", 60, 1), ("even?", 60, 0), ("odd?", 61, 0),
             ("enters_circle", 9)]
    cases = [case(*call, window=window, stop=stop) for call in calls for window in [1, 7, 40] for stop in range(60)]
    ran = build(GIVES_UP).compare(cases)
    points = collections.defaultdict(set)
    for one, (name, _, _) in zip(ran, cases):
        if one.gave_up:
            points[name].add(one.pc)
    # The start and the head of each loop, and also the place after each pass.
    least = {"nested": 3, "callee": 2, "passes": 5, "ticks": 2, "even?": 1, "odd?": 1, "enters_circle": 2}
    assert {name: len(seen) for name, seen in points.items()} == least, dict(points)


def test_an_error_after_a_tail_call_says_so_in_its_stack(build):
    ran = build(GIVES_UP).compare([case(name, n, 0, window=window) for name in ["fails_last", "fails_here", "fails_there"]
                                   for n in [0, 1, 6, 7] for window in [1, 100000]])
    assert all(one.outcome.startswith("RUNTIME-DIVISION-BY-ZERO") and one.gave_up == 1 for one in ran)
    # With a window of 1 the bytecode starts at the last call, so only the saved flag can say how it was made.
    assert any("tail=1" in one.outcome and one.bytecode < 10 for one in ran), ran


def test_a_kernel_is_entered_and_left_at_every_pass(build):
    cases = [case(name, 7, 100, window=window, start=start, to=to)
             for name in ["passes", "ticks"] for window in [3, 100000] for start in range(12) for to in [-1, *range(1, 14)]]
    ran = build(GIVES_UP).compare(cases)
    assert {one.passes for one in ran} >= set(range(7, 13))
    assert any(one.bytecode == 0 and one.passes >= 7 for one in ran)


def test_the_steps_run_out_at_the_same_place(build):
    cases = [case(name, *args, budget=budget, window=window) for name, *args in
             [("nested", 9, 100), ("callee", 9, 100), ("passes", 7, 100), ("ticks", 20, 1), ("even?", 60, 0),
              ("enters_circle", 9)]
             for budget in range(1, 500, 3) for window in [1, 50, 100000]]
    ran = build(GIVES_UP).compare(cases)
    assert sum(one.gave_up for one in ran) > len(ran) // 4


@pytest.mark.parametrize("call", [("nested", 3000, 10**6), ("callee", 3000, 10**6), ("ticks", 10**6, 1),
                                  ("even?", 10**7, 0), ("odd?", 10**7, 0), ("enters_circle", 4000)],
                         ids=lambda call: call[0])
def test_what_a_give_up_does_again_is_a_window_and_one_turn(build, call):
    one, = build(GIVES_UP).compare([case(*call, budget=2_000_000, window=1000)])
    assert one.outcome.startswith("RUNTIME-STEP-LIMIT") and one.gave_up == 1
    turn = {"callee": 60_000, "enters_circle": 60_000}.get(call[0], 100)
    assert one.bytecode <= 1000 + turn


@pytest.mark.parametrize("call", [("then_call", 10**7), ("then_tail", 10**7), ("only_calls", 10**7), ("ca", 10**7, 0)],
                         ids=lambda call: call[0])
def test_a_give_up_after_the_last_loop_does_again_all_since_it(build, call):
    one, = build(GIVES_UP).compare([case(*call, budget=2_000_000, window=1000)])
    assert one.outcome.startswith("RUNTIME-STEP-LIMIT") and one.gave_up == 1
    # The header says so: a saved point there would make this smaller.
    assert one.pc == 0 and one.bytecode == one.steps > 1_999_900


def test_a_deep_recursion_goes_on_in_the_bytecode(build):
    ran = build(GIVES_UP).compare([case("deep", n, depth=depth, max_depth=limit)
                                   for n in [1, 5, 40, 511, 512, 600] for depth in [0, 1, 6, 512] for limit in [3, 41, 10000]])
    assert {one.outcome.split()[0] for one in ran} == {"3:2", "3:6", "3:41", "3:512", "3:513", "3:601",
                                                      "RUNTIME-STACK-OVERFLOW"}
    assert {one.gave_up for one in ran} == {0, 1}


def test_a_circle_of_tail_calls_takes_no_depth(build):
    kernels = (ROOT / "tests" / "fixtures" / "frontend" / "aot_c" / "kernels.agc").read_text(encoding="utf-8")
    ran = build(kernels).compare([case(name, 10**6 + odd, depth=0, max_depth=3)
                                  for name in ["even?", "odd?"] for odd in [0, 1]])
    assert [one.outcome for one in ran] == ["2:1", "2:0", "2:0", "2:1"]
    assert all(one.gave_up == 0 and one.polls > 50 and one.c_stack < 4096 for one in ran), ran


def many_locals():
    lines = ["  v%d = n + %d" % (at, at) for at in range(120)] + ["  if d > 0", "    v0 = locals(n, d - 1)", "  end", ""]
    lines += ["  total = 0"] + ["  total += v%d" % at for at in range(120)] + ["  total % 1000"]
    return "def locals(n: Int, d: Int) -> Int\n%s\nend\n" % "\n".join(lines)


def many_parameters():
    names = ["p%d" % at for at in range(62)]
    lines = ["def parameters("] + ["  %s: Int," % name for name in names] + [") -> Int", "  total = 0", "  if p0 > 0"]
    lines += ["    total = parameters(", "      p0 - 1,"] + ["      %s + 1," % name for name in names[1:]] + ["    )"]
    lines += ["  end", ""] + ["  total = (total + %s) %% 1000" % name for name in names] + ["  total", "end", ""]
    return "\n".join(lines)


def many_locals_in_a_circle():
    lines = ["  v%d = n + %d" % (at, at) for at in range(110)] + ["  if d > 0", "    v0 = ring(n, d - 1)", "  end", ""]
    lines += ["  total = 0"] + ["  total += v%d" % at for at in range(110)]
    return ("def ring(n: Int, d: Int) -> Int\n  return d if n < 0\n\n%s\n  back(n - 1, total %% 1000)\nend\n\n"
            "def back(n: Int, d: Int) -> Int\n  return d if n < 0\n\n  ring(n - 1, 0)\nend\n" % "\n".join(lines))


@pytest.mark.parametrize("cc", ["gcc", "clang"])
@pytest.mark.parametrize("level", ["-O1", "-O2"])
def test_the_deepest_c_stack_is_below_the_limit_of_the_header(build, cc, level):
    header = (ROOT / "vm" / "agentica_aot.h").read_text(encoding="utf-8")
    megabytes = int(re.search(r"#define AGC_AOT_STACK \((\d+) << 20\)", header)[1])
    built = build(program(many_locals(), many_parameters(), many_locals_in_a_circle()), cc, [level])
    ran = built.compare([case("locals", 1, 511, window=1), case("parameters", 511, *[1] * 61, window=1),
                         case("ring", 1, 511, window=1)])
    # A poll at the deepest return measures it. Twice the measure leaves room for another compiler.
    assert all(one.gave_up == 0 and 300_000 < one.c_stack < (megabytes << 20) // 2 for one in ran), ran


def test_float_arithmetic_is_not_contracted(build):
    require(platform.machine() == "x86_64" and " fma " in Path("/proc/cpuinfo").read_text(), "a CPU with FMA is required")
    source = program(looped("fused", "a: Float, b: Float, c: Float", "Float", "a * b + c"))
    cases = [case("fused", 1.0 + 2**-30, 1.0 - 2**-30, -1.0)]
    for cc in ["gcc", "clang"]:
        assert build(source, cc, ["-O3", "-mfma"]).compare(cases)[0].outcome == word(0.0)
    # Not with -ffp-contract=fast: gcc 13 keeps the check of a tag between the two operators, and then it fuses nothing.
    fused = ("if (!agc_aot_mul_f(&r4, r0, r1)) goto give_up;\n  if (!agc_aot_add_f(&r3, r4, r2)) goto give_up;",
             "r3 = agc_aot_float(__builtin_fma(r0.as.f, r1.as.f, r2.as.f));")
    broken = build(source, "gcc", ["-O3", "-mfma"], fused).lines(cases)
    assert broken[1].split()[0] == word(-2**-60), "the case must tell a fused result"


def random_expression(draw, kind, depth):
    if depth == 0:
        return draw.choice({"Int": ["a", "b", "t", "i", str(draw.randrange(9))], "Float": ["x", "y", "0.1", "i.to_f"],
                            "Bool": ["p", "a < i", "x <= y"]}[kind])

    def inner(of):
        return random_expression(draw, of, depth - 1)

    if kind == "Int":
        return "(%s %s %s)" % (inner("Int"), draw.choice("+-*/%+-+"), inner("Int"))
    if kind == "Float":
        return draw.choice(["(%s %s %s)" % (inner("Float"), draw.choice("+-*/"), inner("Float")), "(%s).to_f" % inner("Int")])
    return draw.choice(["(%s %s %s)" % (inner("Int"), draw.choice(["<", "<=", ">", "==", "!="]), inner("Int")),
                        "(%s %s %s)" % (inner("Float"), draw.choice(["<", ">=", "==", "!="]), inner("Float")),
                        "(%s %s %s)" % (inner("Bool"), draw.choice(["and", "or"]), inner("Bool")),
                        "!(%s)" % inner("Bool")])


def random_functions(draw, k):
    """A recursion, a circle of tail calls and a loop that passes or calls them."""
    act = draw.choice(["Task.pass()", "t = t + deep%d(i)" % k, "t = t %% 1000 + round%d(i %% 50, a)" % k, "t = t % 1000"])
    ends = draw.choice(["0..a % 40", "a..b", "1...b % 60", "-3..b % 9"])
    return ["""\
def deep%d(i: Int) -> Int
  return 1 if i <= 0

  deep%d(i - %d) %s %d
end
""" % (k, k, draw.randrange(1, 3), draw.choice("+-*"), draw.randrange(1, 4)), """\
def round%d(i: Int, a: Int) -> Int
  return a if i <= 0

  back%d(i - 1, i, a %s i)
end
""" % (k, k, draw.choice("+-*/%")), """\
def back%d(i: Int, b: Int, a: Int) -> Int
  t = b
  return t if %s

  round%d(i - 1, %s)
end
""" % (k, random_expression(draw, "Bool", 1).replace("x <= y", "t < i").replace("p", "a < t").replace("x", "0.5")
       .replace("y", "1.5"), k, random_expression(draw, "Int", 1)), """\
def loop%d(a: Int, b: Int, x: Float, y: Float, p: Bool) -> Int
  t = %d
  f = %s
  for i in %s
    break if t > 100000000

    if %s
      t = %s
      %s
    else
      f = f + %s
    end

    case t %% 4
      0 -> t += 1
      1, 2 -> next
      _ -> t = t - i %% 5
    end
  end

  return t if f > 0.5

  t - 1
end
""" % (k, draw.randrange(5), draw.choice(["x", "y", "x * y", "a.to_f"]), ends, random_expression(draw, "Bool", 2),
       random_expression(draw, "Int", draw.randrange(1, 3)), act, random_expression(draw, "Float", 1))]


def random_cases(draw, count):
    def number():
        return draw.choice(INTS + [draw.randrange(-100, 100)] * 14)

    def real():
        return draw.choice(FLOATS + [draw.uniform(-9, 9)] * 5)

    arguments = {"deep": lambda: [draw.randrange(-2, 30)], "round": lambda: [draw.randrange(-2, 300), number()],
                 "back": lambda: [draw.randrange(-2, 300), number(), number()],
                 "loop": lambda: [number(), number(), real(), real(), draw.random() < 0.5]}
    for _ in range(count):
        name = draw.choice(sorted(arguments))
        yield name, arguments[name](), dict(
            budget=draw.choice([draw.randrange(1, 400), 20000, 20000]), max_depth=draw.choice([3, 10000, 10000]),
            window=draw.choice([1, 2, 7, 50, 100000]), depth=draw.choice([0, 2, 512]), stop=draw.choice([-1, -1, 0, 1, 5]),
            start=draw.choice([0, 0, 1, 2]), to=draw.choice([-1, -1, 1, 3]))


def check_random_program(build, seed):
    draw = random.Random(seed)
    built = build(program(*(text for k in range(6) for text in random_functions(draw, k))), draw.choice(["gcc", "clang"]))
    ran = built.compare([case("%s%d" % (name, draw.randrange(6)), *args, **numbers)
                         for name, args, numbers in random_cases(draw, 1500)])
    assert any(one.gave_up for one in ran) and any(one.bytecode == 0 for one in ran)


@settings(max_examples=60 if SLOW else 4)
@given(seed=st.integers(0, 2**32))
def test_random_programs_give_what_the_bytecode_gives(build, seed):
    check_random_program(build, seed)
