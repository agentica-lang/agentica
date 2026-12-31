"""The C of compiler/aot, built and run against the interpreter (vm/tests/aot_test.c says how a case runs).

Each case gives the same result, or the same error with its place and stack, and the same number of steps, wherever the
kernel polls, passes or gives up. tests/test_frontend_aot.py has the text of the C.
"""
import collections
import itertools
import platform
import random
import re
import shutil
import struct
from importlib.util import find_spec
from pathlib import Path

import pytest

from tests.agentica_test import ROOT, SLOW, TARGET_OS, WINDOWS, compile_agc, require, run, tool
from tests.aot_support import BARE, GIVES_UP, VERSION, Library, compile_translator, many_locals, program

require(find_spec("hypothesis") is not None, "hypothesis is required (poetry install --only test --no-root)")

from hypothesis import given, settings, strategies as st  # noqa: E402

DRIVER = ROOT / "build" / "vm" / "release" / ("aot-test.exe" if WINDOWS else "aot-test")
# Windows has the gcc of MSYS2 alone. On macOS both names are the clang of Apple.
COMPILERS = ["gcc"] if WINDOWS else ["gcc", "clang"]
X86_64 = platform.machine().lower() in ("x86_64", "amd64")
TRAP = ["-fsanitize=undefined", "-fsanitize-undefined-trap-on-error"]
LEAST, MOST = -2**63, 2**63 - 1
INTS = [LEAST, LEAST + 1, -3037000500, -7, -2, -1, 0, 1, 2, 7, 63, 2**53 + 1, MOST - 1, MOST]
FLOATS = [0.0, -0.0, 1.0, -1.5, 0.1, 1e308, -1e308, 5e-324, float("inf"), float("-inf"), float("nan")]

Ran = collections.namedtuple("Ran", "outcome steps passes polls gave_up pc bytecode c_stack cost")


@pytest.fixture(scope="module")
def build(tmp_path_factory):
    require(DRIVER.is_file(), "the C driver is not built: run make build/vm/release/aot-test")
    # The driver has the interpreter in it.
    sources = [ROOT / "vm" / "tests" / "aot_test.c", *(ROOT / "vm").glob("*.[ch]"), *(ROOT / "vm" / "jit").glob("*.[ch]")]
    require(DRIVER.stat().st_mtime >= max(path.stat().st_mtime for path in sources),
            "the C driver is older than its sources: run make build/vm/release/aot-test")
    made = {}
    translator = compile_translator(tmp_path_factory.mktemp("translator"))

    def built(source, cc="cc", flags=("-O2",), edit=("", ""), version=VERSION):
        key = (source, cc, tuple(flags), edit, version)
        if key not in made:
            made[key] = Program(translator, tmp_path_factory.mktemp("aot"), source, tool(cc), flags, edit, version)
        return made[key]

    return built


class Program(Library):
    """A library whose kernels run each case in the C driver."""

    def lines(self, cases, *words):
        text = "".join(case_line(self.entered, *case) for case in cases)
        result = run([DRIVER, self.bytecode, self.library, *words], stdin=text.encode())
        assert result.code == 0, "%s\nafter %s" % (result.stderr, cases[len(result.stdout.splitlines()) // 2])
        return result.stdout.splitlines()

    def compare(self, cases):
        """Run each case and give what the kernel did; every one must give what the interpreter gives."""
        lines = self.lines(cases)
        assert len(lines) == 2 * len(cases)
        ran = []
        for case, expected, line in zip(cases, lines[::2], lines[1::2]):
            got, _, events = line.partition("; ")
            expected, _, cost = expected.partition("; cost=")
            assert got == expected, "%s: %s" % (case, events)
            outcome, _, steps = got.rpartition(" steps=")
            ran.append(Ran(outcome, int(steps), *(int(part.partition("=")[2]) for part in events.split())))
            assert ran[-1].gave_up or ran[-1].cost == int(cost), "%s: %s, not %s" % (case, events, cost)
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
    if isinstance(value, bytes):
        return "b" + value.hex()
    if isinstance(value, (list, Made)):
        how, items = value if isinstance(value, Made) else (AT_ONCE, value)
        return ",".join(["[%d:%d" % (how, len(items)), *map(word, items)])
    return "4:%d" % struct.unpack("<Q", struct.pack("<d", value))


# How aot-test makes a list (read_list there): the layouts, and at last one that no List[Float] has.
AT_ONCE, APPENDED, WHOLE_VALUES, SLICED, FLOAT32S = range(5)
Made = collections.namedtuple("Made", "how items")


def looped(name, params, result, value):
    """A function that gives `value` inside a loop: bytecode enters only those with one."""
    other = {"Int": "0", "Float": "0.0", "Bool": "false", "Int8": "0"}[result]
    return "def %s(%s) -> %s\n  while true\n    return %s\n  end\n\n  %s\nend\n" % (name, params, result, value, other)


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
WARNED = [*((cc, [level]) for cc in COMPILERS for level in ["-O1", "-O3"]), ("gcc", ["-O2", *TRAP])]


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


def test_a_library_is_taken_for_the_functions_that_it_is_made_from_alone(build, tmp_path):
    cases = case_line(build(SUM).entered, *case("sum", 10)).encode()

    def ran(old, new, library=build(SUM).library):
        assert old in SUM
        path = tmp_path / "other.agc"
        path.write_text(SUM.replace(old, new), encoding="utf-8")
        return run([DRIVER, compile_agc(path, tmp_path / "other.agcb"), library], stdin=cases)

    first, second = ("def %s(n: Int) -> Int\n  n + %d\nend\n" % row for row in [("first", 1), ("second", 2)])
    for change in [("def sum", "# A comment.\ndef sum"), (first + "\n" + second, second + "\n" + first), ("n + 1", "n + 9"),
                   ("def first(n: Int)", "def first(n: Int, unused: Int)")]:
        same = ran(*change)
        assert same.code == 0 and same.stdout.count("3:135 ") == 2, (change, same)
    changes = [("total + scaled", "total - scaled"), ("i < n", "i <= n"), ("i * 3", "i * 4"), ("total = 0", "total = 1"),
               ("scaled(i: Int)", "scaled(i: Int, unused: Int = 1)"),
               ("total + scaled(i)", "total + first(i)"), ("def sum", "def summed")]
    # The library of another release: its translator may have a bug that this one does not have.
    old = build(SUM, version=VERSION + "-old").library
    for change in [*changes, ("def sum", "def sum", old)]:
        other = ran(*change)
        assert other.code == 3 and "another program" in other.stderr, (change, other)


LINKED = [(cc, []) for cc in COMPILERS]
if TARGET_OS == "linux":
    LINKED += [(cc, [flag]) for cc in COMPILERS for flag in [
        "-g", "-Wl,-z,separate-code", "-Wl,-z,noseparate-code", "-Wl,-z,now",
        *(["-fuse-ld=lld"] if shutil.which("ld.lld") else [])]]
    LINKED += [("gcc", ["-flto"])]


@pytest.mark.parametrize("cc, flags", LINKED, ids=[" ".join([cc, *flags]) for cc, flags in LINKED])
def test_the_image_of_a_library_does_what_the_library_does(build, cc, flags):
    built = build(BARE, cc, ["-O2", *flags])
    cases = [case("arms", 5000), case("floats", 5000), case("lines", b"a\n\nbc\n"), case("locals", 3, 500),
             case("callee", 9, 100), case("callee", 9, 5), case("passes", 7, 100, window=7), case("even?", 60, 0, stop=3),
             case("deep", 600), case("fails_last", 5, 0)]
    built.compare(cases)
    assert built.lines(cases, "image") == built.lines(cases)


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


@pytest.mark.parametrize("cc", COMPILERS)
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


def many_reads():
    lines = ["  v%d = %s[k + %d]" % (at, ["xs", "data"][at % 2], at) for at in range(110)]
    lines += ["  if d > 0", "    v0 = reads(xs, data, k, d - 1)", "  end", "", "  total = 0"]
    lines += ["  total += v%d" % at for at in range(110)] + ["  total % 1000"]
    return "def reads(xs: List[Int], data: Bytes, k: Int, d: Int) -> Int\n%s\nend\n" % "\n".join(lines)


@pytest.mark.parametrize("cc", COMPILERS)
def test_hundreds_of_sums_in_a_loop_do_not_keep_the_compiler_busy(build, cc):
    """It takes seconds; clang took minutes (#2469), more than the time that `run` of the tests gives a command."""
    lines = "".join("    total += i + %d\n" % at for at in range(900))
    built = build(program("def sums(n: Int) -> Int\n  total = 0\n  for i in 0...n\n%s  end\n\n  total\nend\n" % lines), cc)
    assert built.compare([case("sums", 3)])[0].outcome == word(3 * sum(range(900)) + 900 * 3)


@pytest.mark.parametrize("cc", COMPILERS)
@pytest.mark.parametrize("level", ["-O1", "-O2"])
def test_the_deepest_c_stack_is_below_the_limit_of_the_header(build, cc, level):
    header = (ROOT / "vm" / "agentica_aot.h").read_text(encoding="utf-8")
    windows, others = re.findall(r"#define AGC_AOT_STACK \((\d+) << 20\)", header)
    megabytes = int(windows if WINDOWS else others)
    built = build(program(many_locals(), many_parameters(), many_locals_in_a_circle(), many_reads()), cc, [level])
    ran = built.compare([case("locals", 1, 511, window=1), case("parameters", 511, *[1] * 61, window=1),
                         case("ring", 1, 511, window=1), case("reads", list(range(150)), bytes(range(150)), 1, 511, window=1)])
    # A poll at the deepest return measures it. Twice the measure leaves room for another compiler.
    assert all(one.gave_up == 0 and 300_000 < one.c_stack < (megabytes << 20) // 2 for one in ran), ran


def test_float_arithmetic_is_not_contracted(build):
    # arm64 always has a fused multiply-add; x86-64 needs a CPU with FMA, which only Linux can be asked about here.
    cpu = Path("/proc/cpuinfo")
    require(not (X86_64 and cpu.is_file()) or " fma " in cpu.read_text(), "a CPU with FMA is required")
    flags = ["-O3", *(["-mfma"] if X86_64 else [])]
    source = program(looped("fused", "a: Float, b: Float, c: Float", "Float", "a * b + c"))
    cases = [case("fused", 1.0 + 2**-30, 1.0 - 2**-30, -1.0)]
    for cc in COMPILERS:
        assert build(source, cc, flags).compare(cases)[0].outcome == word(0.0)
    # Not with -ffp-contract=fast: gcc 13 keeps the check of a tag between the two operators, and then it fuses nothing.
    fused = ("if (!agc_aot_mul_f(&r4, r0, r1)) goto give_up;\n  if (!agc_aot_add_f(&r3, r4, r2)) goto give_up;",
             "r3 = agc_aot_float(__builtin_fma(r0.as.f, r1.as.f, r2.as.f));")
    broken = build(source, "gcc", flags, fused).lines(cases)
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
    built = build(program(*(text for k in range(6) for text in random_functions(draw, k))), draw.choice(COMPILERS))
    ran = built.compare([case("%s%d" % (name, draw.randrange(6)), *args, **numbers)
                         for name, args, numbers in random_cases(draw, 1500)])
    assert any(one.gave_up for one in ran) and any(one.bytecode == 0 for one in ran)


@settings(max_examples=60 if SLOW else 4)
@given(seed=st.integers(0, 2**32))
def test_random_programs_give_what_the_bytecode_gives(build, seed):
    check_random_program(build, seed)


READS = program("""\
def ints(xs: List[Int], from: Int, to: Int) -> Int
  seen = xs.size
  for x in xs
    seen = (seen * 31 + x % 1000) % 1000003
  end

  for i in from..to
    seen = (seen * 31 + xs[i] % 1000) % 1000003
  end

  seen
end
""", """\
def floats(xs: List[Float], from: Int, to: Int) -> Float
  last = 0.0
  for x in xs
    last = x - last * 0.5
  end

  for i in from..to
    last = xs.at(i) - last * 0.5
  end

  last
end
""", """\
def bytes(data: Bytes, from: Int, to: Int) -> Int
  seen = data.length
  for byte in data
    seen = (seen * 31 + byte) % 1000003
  end

  for i in from..to
    seen = (seen * 31 + data[i]) % 1000003
  end

  seen
end
""", """\
def passed_on(xs: List[Int], ys: List[Float], data: Bytes, i: Int) -> Float
  total = 0.0
  for at in 0..i
    total += ints(xs, at, at).to_f + floats(ys, i, i) + bytes(data, i - at, i).to_f
  end

  total
end
""")
# A leaf has 32 items and a node 32 children, and the last 1 to 32 items are in the list itself.
BORDERS = [0, 1, 31, 32, 33, 64, 65, 1024, 1055, 1056, 1057, 1088, 1089]


def reads(kind, size, how=AT_ONCE):
    """Reads of a value with `size` items, each index around its borders and outside it."""
    items = {"ints": [at * 7 - 40 for at in range(size)], "floats": [at / 8 for at in range(size)],
             "bytes": bytes(at % 256 for at in range(size))}[kind]
    value = items if kind == "bytes" else Made(how, items)
    at = {LEAST, -33, -1, 0, 1, 31, 32, 33, 1023, 1024, size - 33, size - 32, size - 1, size, size + 1, size + 32, MOST}
    return [case(kind, value, i, i) for i in sorted(at)] + [case(kind, value, 0, size - 1, window=50),
                                                            case(kind, value, size - 2, size, window=7)]


def check_reads(ran):
    """Only an error leaves the C, and it is the one of an index outside."""
    assert all(one.gave_up == one.outcome.startswith("RUNTIME-") for one in ran)
    return {one.outcome.split()[0] for one in ran if one.gave_up}


@pytest.mark.parametrize("cc, flags", WARNED, ids=[" ".join([cc, *flags[:2]]) for cc, flags in WARNED])
def test_reads_around_the_borders_of_the_leaves(build, cc, flags):
    built = build(READS, cc, flags)
    cases = [one for size in BORDERS for how in [AT_ONCE, APPENDED, WHOLE_VALUES, SLICED] for one in reads("ints", size, how)]
    cases += [one for size in [*BORDERS, 32 * 1024 + 33] for kind in ["floats", "bytes"] for one in reads(kind, size)]
    assert check_reads(built.compare(cases)) == {"RUNTIME-INDEX-OUT-OF-RANGE"}


INDEXES = st.one_of(st.integers(-3, 90), st.sampled_from([LEAST, MOST, 2**32, 2**61]))
SIZES = {"max_size": 80}
MADE = {how: st.sampled_from([AT_ONCE, APPENDED, WHOLE_VALUES, SLICED]) for how in ["ints", "floats"]}
VALUE = {"ints": st.builds(Made, MADE["ints"], st.lists(st.integers(LEAST, MOST), **SIZES)),
         "floats": st.builds(Made, MADE["floats"], st.lists(st.floats(), **SIZES)), "bytes": st.binary(**SIZES)}
READ = st.one_of(*(st.builds(lambda value, from_, count, window, kind=kind: case(kind, value, from_, min(from_ + count, MOST), window=window),
                             VALUE[kind], INDEXES, st.integers(-1, 90), st.sampled_from([1, 13, 100000])) for kind in VALUE),
                 st.builds(lambda xs, ys, data, i, depth: case("passed_on", xs, ys, data, i, depth=depth), VALUE["ints"], VALUE["floats"],
                           VALUE["bytes"], st.integers(-1, 90), st.sampled_from([0, 512])))


@settings(max_examples=300 if SLOW else 40, deadline=None)
@given(cases=st.lists(READ, min_size=1, max_size=20))
def test_a_read_gives_what_the_bytecode_gives(build, cases):
    ran = build(READS, "cc").compare(cases)
    for (_, _, (_, _, _, depth, *_)), one in zip(cases, ran, strict=True):
        failed = one.outcome.startswith("RUNTIME-")
        assert one.gave_up == 1 if failed else depth == 0 or one.gave_up == 0, one


PARSER = program(
    looped("index", "data: Bytes, byte: Int, from: Int", "Int", "data.index(byte, from).unwrap!"),
    looped("first", "data: Bytes, byte: Int", "Int", "Bytes.index(data, byte).unwrap!"),
    looped("number", "data: Bytes, start: Int, length: Int", "Int", "data.to_i(start, length).unwrap!"), """\
def scan(data: Bytes) -> Int
  total = 0
  at = 0
  while at < data.size
    feed = data.index(10, at).unwrap!
    items = data.to_i(at + 1, feed - at - 2).unwrap!
    at = feed + 1
    for _ in 0...items
      feed = data.index(10, at).unwrap!
      return -1 if data[at] != 36

      stop = feed + 1 + data.to_i(at + 1, feed - at - 2).unwrap!
      at = feed + 1
      while at < stop
        total = (total * 31 + data[at]) % 1000000007
        at += 1
      end

      at += 2
    end
  end

  total
end
""", """\
def fields(data: Bytes, rounds: Int) -> Int
  total = 0
  for i in 0...rounds
    total += data.index(10, i).unwrap!
  end

  total
end
""")


def index_of(data, byte, start=0):
    """What Bytes.index gives, by Python: None for nothing found."""
    start += len(data) if start < 0 else 0
    if not (0 <= start <= len(data) and 0 <= byte <= 255):
        return None
    at = data.find(byte, start)
    return None if at < 0 else at


def number_of(data, start, length):
    """What Bytes.to_i gives, by Python: None for a range outside, no number or one that is no Int64."""
    if start < 0 or length < 0 or start + length > len(data) or not re.fullmatch(rb"[+-]?[0-9]+", data[start:start + length]):
        return None
    number = int(data[start:start + length])
    return number if LEAST <= number <= MOST else None


PEERS = {"index": index_of, "first": index_of, "number": number_of}
OUTSIDE = [LEAST, MOST, 2**32]
NUMERAL = st.one_of(st.sampled_from(["", "+", "-", "+-1", "1 ", " 1", "0x1", "\u0661", str(LEAST), str(MOST), str(LEAST - 1), str(MOST + 1),
                                     "+" + str(MOST), "99999999999999999999", "-0", "1/", "1:"]),
                    st.integers(LEAST * 2, MOST * 2).map(str),
                    st.builds(lambda sign, zeros, number: sign + "0" * zeros + str(number), st.sampled_from(["", "+", "-"]),
                              st.integers(0, 200), st.integers(0, MOST + 2)))


@st.composite
def searches(draw):
    data = draw(st.one_of(st.binary(max_size=200), st.text("ab\n\xff", max_size=200).map(lambda text: text.encode("latin-1"))))
    byte = draw(st.one_of(st.sampled_from([10, 97, 255, 0, 128, -1, 256, 266, LEAST, MOST]), st.integers(0, 255)))
    start = draw(st.one_of(st.integers(-len(data) - 2, len(data) + 2), st.sampled_from(OUTSIDE)))
    return draw(st.sampled_from([("index", (data, byte, start)), ("first", (data, byte))]))


@st.composite
def numerals(draw):
    before, numeral, after = draw(st.binary(max_size=5)), draw(NUMERAL).encode(), draw(st.binary(max_size=5))
    data, exact = before + numeral + after, (len(before), len(numeral))
    around = st.tuples(st.integers(-2, len(data) + 2), st.integers(-2, len(data) + 2))
    outside = st.sampled_from([(1, MOST), (MOST, 1), (LEAST, 1), (0, LEAST), (MOST, MOST)])
    return "number", (data, *draw(st.one_of(st.just(exact), around, outside)))


@settings(max_examples=300 if SLOW else 60, deadline=None)
@given(asked=st.lists(st.one_of(searches(), numerals()), min_size=1, max_size=40))
def test_a_search_and_a_numeral_give_what_python_and_the_bytecode_give(build, asked):
    ran = build(PARSER, "cc").compare([case(name, *args) for name, args in asked])
    for (name, args), one in zip(asked, ran, strict=True):
        expected = PEERS[name](*args)
        # Only what has no answer leaves the C.
        assert one.gave_up == (expected is None), (name, args, one)
        assert one.outcome.startswith("RUNTIME-") if expected is None else one.outcome == word(expected), (name, args, one)


@pytest.mark.parametrize("cc, flags", WARNED, ids=[" ".join([cc, *flags[:2]]) for cc, flags in WARNED])
def test_the_edges_of_a_search_and_of_a_numeral(build, cc, flags):
    asked = [("index", (data, byte, start)) for data in [b"", b"\n", b"ab\n\xff\n", b"a" * 64 + b"\n"] for byte in [-1, 0, 10, 255, 256]
             for start in [LEAST, -66, -65, -5, -1, 0, 1, 5, 64, 65, 66, MOST]]
    asked += [("number", (text, 0, len(text))) for text in [
        b"", b"+", b"-", b"7", b"+7", b"-7", b"0" * 200 + b"9", b"-" + b"0" * 200 + b"9", b"12a", b"\xb1", b"1\xff", b"--1", b"/", b":",
        *(b"%d" % number for number in [LEAST - 1, LEAST, LEAST + 1, MOST - 1, MOST, MOST + 1, 10 * MOST, 2**64, 2**64 + 1])]]
    asked += [("number", (b"123", start, length)) for start in [LEAST, -1, 0, 2, 3, 4, MOST] for length in [LEAST, -1, 0, 1, 2, 3, 4, MOST]]
    ran = build(PARSER, cc, flags).compare([case(name, *args) for name, args in asked])
    for (name, args), one in zip(asked, ran, strict=True):
        expected = PEERS[name](*args)
        assert one.gave_up == (expected is None) and (expected is None or one.outcome == word(expected)), (name, args, one)


def test_a_resp_parser_runs_whole_in_c(build):
    parts = [[b"SET", b"key:%d" % at, b"value\r\n%d" % at * (at % 7)] for at in range(50)]
    data = b"".join(b"*%d\r\n" % len(items) + b"".join(b"$%d\r\n%s\r\n" % (len(item), item) for item in items) for items in parts)
    total = 0
    for byte in b"".join(b"".join(items) for items in parts):
        total = (total * 31 + byte) % 1000000007
    whole = [case("scan", data, window=window) for window in [1, 50, 100000]]
    cut = [case("scan", data[:size], window=50) for size in [1, 4, 5, len(data) - 40]] + [case("scan", b"*1\r\n$x\r\n")]
    ends = [case("scan", data, budget=budget) for budget in [1, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 5000]]
    ran = build(PARSER).compare([*whole, *cut, *ends, case("scan", data, max_depth=1), case("scan", data, depth=0)])
    assert all(one.outcome == word(total) and one.gave_up == 0 for one in ran[:3]), ran[:3]
    assert all(one.outcome.startswith("RUNTIME-") and one.gave_up == 1 for one in ran[3:-2]), ran[3:-2]
    # The unwrap! of an Optional is a call, in the C too.
    assert ran[-2].gave_up == ran[-1].gave_up == 1 and ran[-1].outcome == word(total), ran[-2:]


def test_the_bytes_that_a_search_reads_bring_the_next_poll(build):
    data = b"a" * 64000 + b"\n"
    few, many = build(PARSER).compare([case("fields", b"a" * 60 + b"\n", 50, window=10000), case("fields", data, 50, window=10000)])
    assert few.steps == many.steps < 1000 and few.gave_up == many.gave_up == few.polls == few.cost == 0, (few, many)
    # A search of 64,000 bytes costs 1,000 units, or 999 once it starts late.
    assert 49_000 < many.cost <= 50_000 and many.polls >= 4, many


COSTS = program("""\
def found(data: Bytes, from: Int) -> Int = data.index(10, from).unwrap!

def passing(data: Bytes, rounds: Int) -> Int
  total = 0
  for i in 0...rounds
    total += found(data, i)
    total += data.index(10, i * 2).unwrap!
    Task.pass()
  end

  total
end

def ping(data: Bytes, n: Int, total: Int) -> Int
  return total if n == 0

  pong(data, n - 1, total + data.index(10, n).unwrap!)
end

def pong(data: Bytes, n: Int, total: Int) -> Int
  return total if n == 0

  ping(data, n - 1, total - found(data, n) * 2)
end
""")


def test_the_cost_of_calls_passes_and_tail_calls_is_that_of_the_bytecode(build):
    data = b"a" * 6400 + b"\n"
    asked = [(name, args, window, stop) for name, args in [("passing", (data, 9)), ("ping", (data, 18, 0))]
             for window in [1, 50, 1000] for stop in range(-1, 20)]
    ran = build(COSTS).compare([case(name, *args, window=window, stop=stop) for name, args, window, stop in asked])
    for (name, _, window, stop), one in zip(asked, ran, strict=True):
        assert one.gave_up == (0 <= stop < one.polls), (name, window, stop, one)
        # Eighteen searches of 6,400 bytes: some start late and cost a unit less.
        assert one.gave_up or 1700 < one.cost <= 1800, (name, window, stop, one)
    assert {one.gave_up for one in ran} == {0, 1}


def test_an_item_that_its_type_does_not_have_is_for_the_bytecode(build):
    """Only bytecode made by hand has such lists."""
    built = build(READS)
    ran = built.compare([case("ints", [1, 2, True, 3], 0, 0), case("ints", [True] * 70, 0, 0), case("ints", [0.5], 0, 0),
                         case("floats", [1.0, 2], 0, 0), case("floats", Made(FLOAT32S, [0.5] * 40), 3, 35),
                         case("bytes", [1], 0, 0), case("ints", b"a", 0, 0), case("ints", 1, 0, 0)])
    assert all(one.gave_up == 1 for one in ran), ran
