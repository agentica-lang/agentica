"""--max-heap SIZE: a program whose memory would grow past SIZE ends with RUNTIME-HEAP-LIMIT and status 70 (#1113).

The limit is on the collector's heap of the process, which starts at 32M, so the cases use sizes above it and
programs that need far more. A build without the collector counts the bytes it hands out instead.
"""
import json
import os
import platform
import sys

import pytest

from tests.agentica_test import (cli, compile_text, host_only, run, run_vm, scaled, vm_binary, vm_environment,
                                 SKIP_BUILD, other_binary, skip_if)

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


# A hole whose pages went back to the system (nothing else fits in it) lies beside a string that dies only when the
# last one, too big for either hole, is allocated. It runs on one scheduler: with more, a stale pointer that the
# conservative scan finds can keep that string.
JOINS_HOLES = """\
def second() -> String
  hole = "a" * 41943040
  beside = "b" * 20971520
  puts(hole.length)
  beside
end

def hold() -> Int
  kept = second()
  total = 0
  for i in 1..40
    total += ("y" * (44040192 + i)).length
  end
  total + kept.length
end

def main() -> Void
  puts(hold())
  puts(("c" * 52428800).length)
end
"""


@host_only(sys.platform != "linux" or platform.machine() != "x86_64",
           "the sizes fit the heap layout of Linux x86_64; on arm64 the loop runs out with AGENTICA_GC_UNMAP=off too")
@skip_if(OTHER_BUILD, SKIP_BUILD, "needs the collector of the default build")
def test_a_large_string_takes_returned_and_mapped_holes_together(tmp_path):
    """The addresses of a run leave no such hole in 2-6% of the runs, with AGENTICA_GC_UNMAP=off too, so it may try
    again: without the second request of large_block (vm/value.c) no run passes."""
    program = compile_text(JOINS_HOLES, "holes", tmp_path)
    env = vm_environment({"AGENTICA_GC_HEAP": "120M", "AGENTICA_GC_UNMAP": None, "AGENTICA_SCHEDULERS": "1",
                          "GC_UNMAP_THRESHOLD": None, "GC_INITIAL_HEAP_SIZE": None})
    for _ in range(3):
        got = run_vm(program, "--max-heap", "120M", timeout=scaled(60), env=env)
        if got.code == 0:
            break
    assert (got.code, got.stdout) == (0, "41943040\n1782580020\n52428800\n"), got.stderr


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


# The other bad sizes are agc_gc_heap_parse's, in vm/tests/gc_thread_test.c. "0" and "1025G" pass the front end and
# are refused at launch (vm/launch.c).
@pytest.mark.parametrize("size", ["0", "x", "1025G"])
def test_a_bad_size_is_refused(tmp_path, size):
    bytecode = compile_text("def main() -> Void\n  puts(1)\nend\n", "one", tmp_path)
    source = tmp_path / "one.agc"
    for words in ([*cli(), "run", "--max-heap", size, "--", bytecode], [*cli(), "--max-heap", size, source]):
        result = run(words, timeout=scaled(60))
        assert (result.code, result.stdout) == (2, "") and "--max-heap" in result.stderr, result
