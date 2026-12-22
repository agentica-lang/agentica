"""--max-depth N: the most calls that nest in a task, 10,000 without the flag (#2267).

Past the limit the run ends with RUNTIME-STACK-OVERFLOW, at the same call and with the same stack in the interpreter
and in compiled code. The bound of nested native callbacks is another one (tests/test_vm_native.py).
"""
import json

import pytest

from tests.agentica_test import SKIP_BUILD, cli, compile_text, run, run_vm, scaled, skip_if, vm_environment
from tests.test_vm_heap_limit import OTHER_BUILD

CODE = "RUNTIME-STACK-OVERFLOW"
MOST = 1_000_000
JIT_MODES = ["off", "on", "always"]

# `main` is at depth 1 and sum of N items at N + 1 more, so N items need a limit of N + 2.
RECURSES = """\
def sum(items: List[Int], at: Int) -> Int
  return 0 if at == items.size

  items[at] + sum(items, at + 1)
end

def main() -> Void
  items = (0...System.args()[0].to_i!).to_a
  puts(sum(items, 0))
end
"""

# Each level adds a user call, and one more for the block of a builtin; tasks recurse at once.
BLOCKS = """\
def mapped(n: Int) -> Int
  return 0 if n == 0

  [n].map { |x| mapped(x - 1) }.sum + 1
end

def sorted(n: Int) -> Int
  return 0 if n == 0

  [n].sort_by { |x| sorted(x - 1) }.size + n - 1
end

def reduced(n: Int) -> Int
  return 0 if n == 0

  [n].reduce(1) do |total: Int, x: Int| total + reduced(x - 1) end
end

def main() -> Void
  n = System.args()[0].to_i!
  puts(mapped(n))
  puts(sorted(n))
  puts(reduced(n))
  tasks = (0...8).to_a.map { |_| Task.spawn { mapped(n) } }
  puts(tasks.map { |t| Task.await(t) }.sum)
end
"""

DOWN = """\
def down(n: Int) -> Int
  return 0 if n == 0

  1 + down(n - 1)
end

"""

ONE = "def main() -> Void\n  puts(1)\nend\n"


@pytest.fixture(scope="module")
def recurses(tmp_path_factory):
    return compile_text(RECURSES, "recurses", tmp_path_factory.mktemp("max_depth"))


@pytest.mark.parametrize("jit", JIT_MODES)
@pytest.mark.parametrize("limit", [2, 300, 9_999, 10_000, 50_000])
def test_a_call_past_the_limit_fails_and_one_at_it_runs(recurses, jit, limit):
    flags = ["--jit", jit] + ([] if limit == 10_000 else ["--max-depth", str(limit)])
    items = limit - 2
    result = run_vm(recurses, *flags, args=[str(items)], timeout=scaled(60))
    assert (result.code, result.stdout, result.stderr) == (0, "%d\n" % (items * (items - 1) // 2), ""), result

    result = run_vm(recurses, "--json", *flags, args=[str(items + 1)], timeout=scaled(60))
    found = json.loads(result.stderr)
    assert (result.code, result.stdout, found["code"]) == (1, "", CODE), result
    assert found["range"]["start"] == {"line": 4, "column": 15}, found
    assert len(result.stderr) < 4000, result


@pytest.mark.parametrize("jit", JIT_MODES)
def test_blocks_of_builtins_and_many_tasks_recurse_past_the_default(tmp_path, jit):
    bytecode = compile_text(BLOCKS, "blocks", tmp_path)
    result = run_vm(bytecode, "--jit", jit, "--max-heap", "1G", "--max-depth", "50000", args=["20000"],
                    timeout=scaled(120))
    assert (result.code, result.stderr) == (0, ""), result
    assert result.stdout == "20000\n20000\n20000\n160000\n", result
    result = run_vm(bytecode, "--json", "--jit", jit, args=["20000"], timeout=scaled(120))
    assert (result.code, json.loads(result.stderr)["code"]) == (1, CODE), result


# Over 16 registers for each call, so the 2^24 registers of a task end the recursion before the limit.
WIDE = """\
def wide(n: Int, a: Int, b: Int, c: Int, d: Int, e: Int, f: Int, g: Int, h: Int, i: Int, j: Int, k: Int) -> Int
  return 0 if n == 0

  s = a + b
  t = c + d
  u = e + f
  v = g + h
  w = i + j
  1 + wide(n - 1, s, t, u, v, w, f, g, h, i, j, k)
end

def main() -> Void
  puts(wide(999_998, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
end
"""


@pytest.mark.slow
@pytest.mark.parametrize("jit", ["off", "always"])
def test_calls_reach_the_largest_limit_or_end_at_the_registers_of_a_task(tmp_path, jit):
    flags = ["--jit", jit, "--max-heap", "1G", "--max-depth", str(MOST)]
    small = compile_text(DOWN + "def main() -> Void\n  puts(down(%d))\nend\n" % (MOST - 2), "small", tmp_path)
    result = run_vm(small, *flags, timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, "%d\n" % (MOST - 2), ""), result
    result = run_vm(compile_text(WIDE, "wide", tmp_path), "--json", *flags, timeout=scaled(120))
    found = json.loads(result.stderr)
    assert (result.code, result.stdout, found["code"]) == (1, "", CODE), result
    assert found["range"]["start"] == {"line": 9, "column": 7}, found
    assert found["stack"][0]["repeat"] < MOST - 2, found


# An evacuation of the young chunks reads every register of the task: at this depth they are over 10 MB, and the 100 MB
# of strings made there may not have them read once for each MB. Under a --max-heap that is nearly full they are: a
# collection frees no chunk that waits for an evacuation.
@skip_if(OTHER_BUILD, SKIP_BUILD, "needs the young chunks of the default build")
def test_a_deep_task_that_allocates_is_evacuated_once_a_megabyte_only_near_the_heap_limit(tmp_path):
    source = DOWN.replace("return 0 if", "return burn(1_800_000, 0) if") + """\
def burn(n: Int, total: Int) -> Int
  return total if n == 0

  burn(n - 1, total + "item #{n}".length)
end

def main() -> Void
  puts(down(200000) > 0)
end
"""
    bytecode = compile_text(source, "deep_alloc", tmp_path)

    def evacuations(*flags):
        trace = tmp_path / ("trace%d" % len(flags))
        env = vm_environment({"AGENTICA_VM_TRACE": "gc", "AGENTICA_VM_TRACE_FILE": str(trace)})
        result = run_vm(bytecode, "--max-depth", "300000", *flags, env=env, timeout=scaled(120))
        assert (result.code, result.stdout) == (0, "true\n"), result
        return trace.read_text(encoding="utf-8").count(" evacuate ")

    free = evacuations()
    assert 0 < free < 30
    assert evacuations("--max-heap", "56M") > 1.5 * free


# The front end needs a deeper stack than 1 to compile the program, and keeps its own limit.
def test_a_limit_of_one_runs_main_alone_from_its_source(tmp_path):
    source = tmp_path / "one.agc"
    source.write_text(ONE, encoding="utf-8")
    result = run([*cli(), "--no-cache", "--max-depth", "1", source], timeout=scaled(60))
    assert (result.code, result.stdout, result.stderr) == (0, "1\n", ""), result


@pytest.mark.parametrize("value", ["0", "-1", "x", "", "1.5", "10K", str(MOST + 1), "9" * 30])
def test_a_bad_depth_is_refused_by_both_commands(tmp_path, value):
    bytecode = compile_text(ONE, "one", tmp_path)
    text = "--max-depth needs an integer from 1 to %d\n" % MOST
    for name, words in (("agentica run", ["run", "--max-depth", value, "--", bytecode]),
                        ("agentica", ["--max-depth", value, tmp_path / "one.agc"])):
        result = run([*cli(), *words], timeout=scaled(60))
        assert (result.code, result.stdout, result.stderr) == (2, "", "%s: %s" % (name, text)), result


PROJECT = {
    "test/deep_test.agc": DOWN + """\
def main() -> Void
  Test.run([Test.test("a test") do Test.eq(down(20000), 20000) end])
end
""",
    "specs/steps.agc": 'import BDD from "std/bdd"\n\n' + DOWN + """\
def main() -> Void
  BDD.run([BDD.step("a deep step") do |ctx, _args| BDD.assert(ctx, down(20000) == 20000, "wrong") end])
end
""",
    "specs/deep.agc": DOWN + "def main() -> Void\n  puts(down(20000))\nend\n",
    "specs/deep.feature": """\
Feature: depth
  Scenario: a step
    Given a deep step

  Scenario: a program under test
    Given the Agentica program "deep.agc"
    Then the program exits with code 0 within 20000 milliseconds
""",
}


@pytest.mark.parametrize("before, after, passed", [
    ([], [], 0), (["--max-depth", "50000"], [], 3), ([], ["--max-depth", "50000"], 3),
], ids=["default", "before", "after"])
def test_the_flag_reaches_every_process_of_agentica_test(tmp_path, before, after, passed):
    for name, text in PROJECT.items():
        path = tmp_path / name
        path.parent.mkdir(exist_ok=True)
        path.write_text(text, encoding="utf-8")
    result = run([*cli(), "--json", *before, "test", *after], cwd=tmp_path, env=vm_environment(), timeout=scaled(120))
    report = json.loads(result.stdout)
    assert (report["passed"], report["failed"]) == (passed, 3 - passed), result


@pytest.mark.parametrize("before, after", [
    ([], ["--max-depth", "0"]), ([], ["--max-depth", str(MOST + 1)]),
    ([], ["--max-depth", "5", "--max-depth", "5"]), (["--max-depth", "5"], ["--max-depth", "5"]),
])
def test_agentica_test_refuses_a_bad_depth_as_a_usage_error(tmp_path, before, after):
    result = run([*cli(), "--json", *before, "test", *after], cwd=tmp_path, timeout=scaled(60))
    assert result.code == 2 and "RUNTIME-BDD-USAGE" in result.stdout and "--max-depth" in result.stdout, result
