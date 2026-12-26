"""--max-heap SIZE: a program whose memory would grow past SIZE ends with RUNTIME-HEAP-LIMIT and status 70 (#1113).

The limit is on the collector's heap of the process, which starts at 32M, so the cases use sizes above it and
programs that need far more. A build without the collector counts the bytes it hands out instead.
"""
import json
import os

import pytest

from tests.agentica_test import (cli, compile_text, run, run_vm, scaled, vm_binary, vm_environment, SKIP_BUILD,
                                 other_binary, skip_if, write_tree)

# A sanitizer build has no collector, and a GC stress build collects at every allocation.
OTHER_BUILD = other_binary() or any(
    mark in vm_binary().read_bytes() for mark in (b"__asan_init", b"__tsan_init"))

# Keeps every string it makes.
GROWS = """\
def main() -> Void
  kept: List[String] = []
  n = 0
  while true
    kept = kept.push("item number #{n} with some text to take space")
    n += 1
    if n == 1000
      puts(kept.size)
      IO.flush()
    end

  end

end
"""

# Makes 150 MB of strings and keeps none.
CHURNS = """\
def main() -> Void
  n = 0
  total = 0
  while n < 3000000
    text = "item number #{n} with some text to take space"
    total += text.length
    n += 1
  end

  puts(total)
end
"""

# 400 rounds of 20,000 garbage strings and 32 parses of an 8 KB array. A few MB are live, the heap is full of garbage
# whenever the parser asks for memory, and the parser's memory is malloc'd, outside the collector: the run ends early
# unless that memory gets a collection before it is refused. Many small parses rather than one large one: marking is
# conservative, and a stray pointer into a dead list keeps the whole list alive, so each list must be small next to
# the limit (#1681).
ROUNDS = """\
def main() -> Void
  numbers = "1"
  k = 0
  while k < 12
    numbers = numbers + "," + numbers
    k += 1
  end

  text = "[" + numbers + "]"
  round = 0
  parsed = 0
  while round < 400
    n = 0
    total = 0
    while n < 20000
      total += "garbage string number #{n}".length
      n += 1
    end

    piece = 0
    while piece < 32
      if JSON.parse(text).ok? and total > 0
        parsed += 1
      end

      piece += 1
    end

    round += 1
  end

  puts(parsed)
end
"""

# Eight tasks that each keep every string they make.
MANY_GROW = """\
def grower(k: Int) -> Int
  kept: List[String] = []
  n = 0
  while true
    kept = kept.push("item number #{n} of #{k} with some text to take space")
    n += 1
  end

  kept.size
end

def main() -> Void
  ids = (0...8).to_a.map { |k| Task.spawn { grower(k) } }
  for t in ids
    Task.await(t)
  end

end
"""

# A call of scrypt with n = 32768 and r = 8 takes 32 MiB, one with n = 65536 takes 64 MiB. `alone` tries until the memory
# of the cancelled calls is back: a running one goes on to its end.
KDF = """\
def derive(n: Int, p: Int = 1) -> Result[Bytes] = OpenSSL.KDF.scrypt("password".bytes, "salt".bytes, n, 8, p, 32)

# 16 MiB for a while, four lanes of work.
def busy() -> Bool = derive(16384, 4).ok?

def alone(tries: Int) -> Bool
  return true if derive(32768).ok?
  return false if tries == 0
  Task.sleep(20)
  alone(tries - 1)
end

def main() -> Void
  case derive(65536)
    error(e) -> puts(e.kind)
    ok(_) -> puts("fits")
  end

  puts((1..4).to_a.all? do |_| derive(32768).ok? end)
  tasks = (1..6).to_a.map do |_| Task.spawn(&busy) end
  fit = tasks.count { |t| Task.await(t) }
  puts(fit > 0 and fit < 6)
  puts(derive(32768).ok?)
  cancelled = (1..3).to_a.map do |_| Task.spawn(&busy) end
  Task.sleep(0)
  cancelled.each do |t| Task.cancel(t) end
  puts(alone(500))
end
"""

# 20 MB of garbage before each 48 MiB of scrypt: a call finds no room under 64 MiB until a collection frees it. Strings
# that no list holds, so a stray pointer keeps one of them alive and not all (ROUNDS).
KDF_AFTER_GARBAGE = """\
def main() -> Void
  round = 0
  fit = 0
  while round < 10
    n = 0
    total = 0
    while n < 1000
      total += ("x" * (20000 + n)).length
      n += 1
    end

    if OpenSSL.KDF.scrypt("a".bytes, "b".bytes, 32768, 12, 1, 32).ok? and total > 0
      fit += 1
    end

    round += 1
  end

  puts(fit)
end
"""

# 200 MB of strings of 20 KB, each in a small value that is dropped at once. The holder is in a young chunk of its task
# (vm/nursery.c), where it takes 100 bytes or so; the string is in the collector.
HOLDERS = """\
struct Box
  text: String
end

def text(k: Int) -> String = "x" * (20000 + k % 10)

def in_list(k: Int) -> Int = [text(k)].size

def in_map(k: Int) -> Int
  map: Map[Int, String] = {}
  map.put(k, text(k)).size
end

def in_struct(k: Int) -> Int
  box = Box(text: text(k))
  box.text.size - 19999
end

def in_closure(k: Int) -> Int
  held = text(k)
  less: Fn[Int, Int] = ->(n) { held.size - n }
  less.call(19999)
end

def rounds(hold: Fn[Int, Int]) -> Int
  total = 0
  for k in 0...10000
    total += hold.call(k)
  end

  total
end

def main() -> Void
  puts(rounds(&HOLD) > 0)
end
"""

# The strings come from other tasks, each in a list, so they do not count for the task that receives them: only a
# collection tells it that it keeps too much.
RECEIVED = """\
def feed(out: Channel[List[String]]) -> Void
  for k in 0...500
    out.send(["x" * (200000 + k % 10)], 60000).unwrap!
  end
end

def main() -> Void
  texts: Channel[List[String]] = Channel.new(16)
  4.times do |_| Task.spawn { feed(texts) } end
  seen = 0
  while seen < 2000
    seen += [texts.recv(60000).unwrap!].size
  end

  puts(seen)
end
"""

# 100 tasks that take turns, each with a window of its own.
MANY_HOLD = """\
def work(id: Int) -> Int
  total = 0
  for k in 0...1000
    total += ["x" * (20000 + k + id)].size
  end

  total
end

def main() -> Void
  tasks = (1..100).to_a.map { |id| Task.spawn { work(id) } }
  puts(tasks.map { |t| Task.await(t) }.sum)
end
"""

# Each delete of a map that has as many dead keys as live ones copies its list of keys, 64 KB here.
MAP_KEYS = """\
def main() -> Void
  empty: Map[Int, Int] = {}
  full = (0...4000).to_a.reduce(empty) do |map, k| map.put(k, k) end
  half = (0...2000).to_a.reduce(full) do |map, k| map.delete(k) end
  total = 0
  for k in 0...4000
    total += half.delete(2000 + k % 2000).size
  end

  puts(total)
end
"""

CODE = "RUNTIME-HEAP-LIMIT"


def test_a_program_that_keeps_growing_ends_with_the_heap_limit(tmp_path):
    bytecode = compile_text(GROWS, "grows", tmp_path)
    result = run_vm(bytecode, "--max-heap", "64M", timeout=scaled(120))
    assert (result.code, result.stdout) == (70, "1000\n") and result.stderr.count("\n") == 1, result
    assert result.stderr.startswith("agentica: %s: " % CODE), result
    result = run_vm(bytecode, "--json", "--max-heap", str(64 << 20), timeout=scaled(120))
    assert (result.code, result.stdout) == (70, "1000\n"), result
    assert json.loads(result.stderr)["code"] == CODE, result


@skip_if(OTHER_BUILD, SKIP_BUILD, "needs the collector of the default build")
def test_schedulers_that_reach_the_limit_together_write_one_line(tmp_path):
    bytecode = compile_text(MANY_GROW, "many", tmp_path)
    env = vm_environment({"AGENTICA_SCHEDULERS": "4"})
    for _ in range(3):
        result = run_vm(bytecode, "--max-heap", "64M", timeout=scaled(120), env=env)
        assert result.code == 70 and result.stderr.count(CODE) == 1, result


def test_the_flag_reaches_a_program_run_from_its_source(tmp_path):
    source = tmp_path / "grows.agc"
    source.write_text(GROWS, encoding="utf-8")
    result = run([*cli(), "--max-heap", "64M", source], timeout=scaled(120))
    assert result.code == 70 and CODE in result.stderr, result


@skip_if(OTHER_BUILD, SKIP_BUILD, "needs the collector of the default build")
def test_garbage_does_not_count(tmp_path):
    result = run_vm(compile_text(CHURNS, "churns", tmp_path), "--max-heap", "48M", timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, "142888890\n", ""), result


@skip_if(OTHER_BUILD, SKIP_BUILD, "needs the collector of the default build")
@pytest.mark.parametrize("schedulers", ["1", "4"])
@pytest.mark.parametrize("name, text, out", [
    *((hold, HOLDERS.replace("HOLD)", hold + ")"), "true") for hold in ("in_list", "in_map", "in_struct", "in_closure")),
    ("received", RECEIVED, "2000"), ("many", MANY_HOLD, "100000"),
    ("map_keys", MAP_KEYS, "7996000")])
def test_what_dropped_values_hold_does_not_count(tmp_path, name, text, out, schedulers):
    result = run_vm(compile_text(text, name, tmp_path), "--schedulers", schedulers, "--max-heap", "64M",
                    timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, out + "\n", ""), result


def test_a_limit_under_the_starting_heap_only_stops_its_growth(tmp_path):
    source = tmp_path / "small.agc"
    source.write_text('def main() -> Void\n  puts(JSON.parse("[1, 2]").ok?)\nend\n', encoding="utf-8")
    result = run([*cli(), "--max-heap", "8M", source], timeout=scaled(60))
    assert (result.code, result.stdout, result.stderr) == (0, "true\n", ""), result


@skip_if(OTHER_BUILD, SKIP_BUILD, "needs the collector of the default build")
@pytest.mark.parametrize("size", ["8M", "32M"])
def test_garbage_does_not_count_against_a_json_parse(tmp_path, size):
    result = run_vm(compile_text(ROUNDS, "rounds", tmp_path), "--max-heap", size, timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, "12800\n", ""), result


@pytest.mark.parametrize("schedulers", ["1", "4"])
def test_scrypt_that_does_not_fit_is_an_error_and_the_program_goes_on(tmp_path, schedulers):
    bytecode = compile_text(KDF, "kdf", tmp_path)
    result = run_vm(bytecode, "--schedulers", schedulers, "--max-heap", "64M", timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, "crypto.failed\n" + "true\n" * 4, ""), result
    result = run_vm(bytecode, "--schedulers", schedulers, timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, "fits\ntrue\nfalse\ntrue\ntrue\n", ""), result


@skip_if(OTHER_BUILD, SKIP_BUILD, "needs the collector of the default build")
def test_garbage_does_not_count_against_scrypt(tmp_path):
    result = run_vm(compile_text(KDF_AFTER_GARBAGE, "after", tmp_path), "--max-heap", "64M", timeout=scaled(120))
    assert (result.code, result.stdout, result.stderr) == (0, "10\n", ""), result


# The other bad sizes are agc_gc_heap_parse's, in vm/tests/gc_thread_test.c. "0" and "1025G" pass the front end and
# are refused at launch (vm/launch.c).
@pytest.mark.parametrize("size", ["0", "x", "1025G"])
def test_a_bad_size_is_refused(tmp_path, size):
    bytecode = compile_text("def main() -> Void\n  puts(1)\nend\n", "one", tmp_path)
    source = tmp_path / "one.agc"
    for words in ([*cli(), "run", "--max-heap", size, "--", bytecode], [*cli(), "--max-heap", size, source]):
        result = run(words, timeout=scaled(60))
        assert (result.code, result.stdout) == (2, "") and "--max-heap" in result.stderr, result


HOG = """\
def hog() -> Int
  (1..400).to_a.map { |i| "x" * (1048576 + i) }.size
end

"""

PROJECT = {
    "test/a_big_test.agc": HOG + """\
def test_big() -> Result[Void]
  Test.assert(hog() == 400, "size")
end
""",
    "test/b_small_test.agc": """\
def test_small() -> Result[Void]
  Test.assert(true, "small")
end
""",
    "specs/steps.agc": 'import BDD from "std/bdd"\n\n' + HOG + """\
def main() -> Void
  BDD.run([BDD.step("a big step") do |ctx, _args| BDD.assert(ctx, hog() == 400, "size") end])
end
""",
    "specs/hog.agc": HOG + "def main() -> Void\n  puts(hog())\nend\n",
    "specs/heap.feature": """\
Feature: heap
  Scenario: a step
    Given a big step

  Scenario: a program under test
    Given the Agentica program "hog.agc"
    Then the program exits with code 0 within 60000 milliseconds
""",
}


@pytest.mark.parametrize("before, after", [(["--max-heap", "64M"], []), ([], ["--max-heap", "64M", "--jobs", "4"])],
                         ids=["before", "after"])
def test_the_flag_reaches_every_process_of_agentica_test(tmp_path, before, after):
    write_tree(tmp_path, PROJECT)
    result = run([*cli(), "--json", *before, "test", *after], cwd=tmp_path, env=vm_environment(), timeout=scaled(180))
    report = json.loads(result.stdout)
    assert (result.code, report["passed"], report["failed"]) == (1, 1, 3), result
    assert result.stdout.count(CODE) >= 2 and "a_big_test.agc" in result.stdout, result


@pytest.mark.parametrize("before, after", [
    ([], ["--max-heap", "0"]), ([], ["--max-heap", "zz"]), ([], ["--max-heap", "1025G"]), ([], ["--max-heap"]),
    ([], ["--max-heap", "1G", "--max-heap", "1G"]), (["--max-heap", "1G"], ["--max-heap", "1G"]),
])
def test_agentica_test_refuses_a_bad_size_as_a_usage_error(tmp_path, before, after):
    result = run([*cli(), "--json", *before, "test", *after], cwd=tmp_path, timeout=scaled(60))
    assert result.code == 2 and "RUNTIME-BDD-USAGE" in result.stdout, result
