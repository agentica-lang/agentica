"""The vendored libgc spins with a CPU hint before it sleeps on a contended lock (vm/third_party/gc_build.c, #2175).

clang drops libgc's own spin loop, so without the wrapper `GC_generic_lock` holds no hint and allocating tasks wake
each other through futexes. The case reads the built binary; `make vendored-test` runs it on the vendored link.
"""
import platform
import re
import subprocess
import sys

from tests.agentica_test import (
    SKIP_BUILD, SKIP_HOST_ONLY, compile_text, host_only, run, run_vm, scaled, skip, tool, vm_binary, vm_environment,
)

HINTS = {"x86_64": "pause", "aarch64": "isb"}


def linked_libraries(path):
    out = subprocess.run([tool("readelf"), "-d", str(path)], capture_output=True, text=True, check=True).stdout
    return re.findall(r"\(NEEDED\).*\[(.+)\]", out)


def lock_instructions(path):
    """The instructions of GC_generic_lock and its split-off parts (gcc names them GC_generic_lock.part.N)."""
    out = subprocess.run([tool("objdump"), "-d", "--no-show-raw-insn", str(path)],
                         capture_output=True, text=True, check=True).stdout
    blocks = re.findall(r"^[0-9a-f]+ <GC_generic_lock(?:\.[\w.]+)?>:\n(.*?)(?:\n\n|\Z)", out, re.M | re.S)
    return [line.split("\t")[-1].split()[0] for block in blocks for line in block.splitlines() if "\t" in line]


@host_only(sys.platform != "linux", "reads the ELF binary with binutils; the release check is Linux")
def test_the_vendored_libgc_lock_spins_with_the_cpu_hint():
    hint = HINTS.get(platform.machine())
    if hint is None:
        skip(SKIP_HOST_ONLY, "no spin hint is defined for %s" % platform.machine())
    vm = vm_binary()
    if any(name.startswith("libgc.") for name in linked_libraries(vm)):
        skip(SKIP_BUILD, "this binary links the system libgc (AGENTICA_GC=system), which the wrapper does not build")
    instructions = lock_instructions(vm)
    assert instructions, "GC_generic_lock is not in %s (stripped, or libgc renamed it)" % vm
    assert hint in instructions, (
        "GC_generic_lock has no %s: its spin has no CPU hint (is vm/third_party/gc_build.c built?)" % hint)


RSS = r"""
def rss() -> Void
  for line in File.read_text("/proc/self/status").unwrap!.split("\n")
    if line.start_with?("VmRSS")
      puts(line)
    end
  end
end

"""


def require_vendored_libgc():
    vm = vm_binary()
    if "no libgc" in run([vm, "--version"], env=vm_environment()).stdout:
        skip(SKIP_BUILD, "the sanitizer build has no collector")
    if any(name.startswith("libgc.") for name in linked_libraries(vm)):
        skip(SKIP_BUILD, "system libgc may lack unmapping support")


@host_only(sys.platform != "linux", "resident memory comes from /proc/self/status")
def test_the_collector_returns_idle_pages_after_a_peak(tmp_path):
    require_vendored_libgc()
    # Keep one string in four so the 4 MiB temporaries cannot reuse the 3 MiB gaps, and build the peak in 12
    # independent batches so a single stale pointer on a conservative scan can pin at most 6 MiB.
    program = compile_text(RSS + """def peak(group: Int) -> List[String]
  if group == 12
    rss()
    return []
  end
  batch = (1..8).to_a.map { |i| "x" * (1048576 + group * 8 + i) }
  rest = peak(group + 1)
  batch.select { |s| s.length % 4 == 0 } + rest
end

def main() -> Void
  kept = peak(0)
  total = 0
  for i in 1..96
    total += ("y" * (4194304 + i)).length
  end
  rss()
  puts(total + kept.size)
end
""", "unmap", tmp_path)

    def resident(setting, threshold=None):
        env = vm_environment({"AGENTICA_GC_UNMAP": setting, "GC_UNMAP_THRESHOLD": threshold,
                              "AGENTICA_GC_HEAP": "120M", "GC_INITIAL_HEAP_SIZE": None})
        result = run_vm(program, "--max-heap", "120M", env=env)
        assert result.code == 0, result.stderr
        peak, end, total = result.stdout.splitlines()
        assert int(total) == 24 + 96 * 4194304 + sum(range(1, 97))
        return int(peak.split()[1]), int(end.split()[1])

    for setting in (None, "", "1"):
        peak, end = resident(setting)
        assert end < peak * 0.8, setting
    for setting, threshold in (("off", None), ("0", None), (None, "0"), ("1", "0")):
        peak, end = resident(setting, threshold)
        assert end > peak * 0.9


@host_only(sys.platform != "linux", "resident memory comes from /proc/self/status")
def test_gc_start_returns_idle_pages_after_a_peak(tmp_path):
    require_vendored_libgc()
    quiet = compile_text(RSS + """def peak() -> Int
  strings = (1..96).to_a.map { |i| "x" * (1048576 + i) }
  rss()
  strings.size
end

def main() -> Void
  size = peak()
  before = GC.stat
  GC.start
  after = GC.stat
  rss()
  puts(size)
  puts(after.count > before.count)
  puts(after.heap_bytes < before.heap_bytes)
end
""", "quiet", tmp_path)
    for young in ("all", "off"):
        env = vm_environment({"AGENTICA_GC_UNMAP": "off", "GC_UNMAP_THRESHOLD": None, "AGENTICA_GC_YOUNG": young})
        result = run_vm(quiet, "--max-heap", "160M", env=env)
        assert result.code == 0, result.stderr
        peak_line, end_line, *checks = result.stdout.splitlines()
        assert checks == ["96", "true", "true"]
        assert int(end_line.split()[1]) < int(peak_line.split()[1]) * 0.8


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
def test_a_large_string_takes_returned_and_mapped_holes_together(tmp_path):
    """The addresses of a run leave no such hole in 2-6% of the runs, with AGENTICA_GC_UNMAP=off too, so it may try
    again: without the second request of large_block (vm/value.c) no run passes."""
    require_vendored_libgc()
    program = compile_text(JOINS_HOLES, "holes", tmp_path)
    env = vm_environment({"AGENTICA_GC_HEAP": "120M", "AGENTICA_GC_UNMAP": None, "AGENTICA_SCHEDULERS": "1",
                          "GC_UNMAP_THRESHOLD": None, "GC_INITIAL_HEAP_SIZE": None})
    for _ in range(3):
        got = run_vm(program, "--max-heap", "120M", timeout=scaled(60), env=env)
        if got.code == 0:
            break
    assert (got.code, got.stdout) == (0, "41943040\n1782580020\n52428800\n"), got.stderr


def test_gc_start_is_safe_under_concurrency_young_and_step_limit(tmp_path):
    program = compile_text("""def allocate(n: Int) -> Int
  total = 0
  for i in 1..n
    total += ("a" * 4096 + "#{i}").length
  end
  total
end

def worker(i: Int) -> Int
  before = GC.stat
  if i % 2 == 0
    GC.start
  else
    GC.collect
  end
  after = GC.stat
  ok_count = after.heap_bytes == 0 or after.count > before.count
  ok_free = after.free_bytes >= 0 and after.free_bytes <= after.heap_bytes
  if ok_count and ok_free
    allocate(50)
  else
    -1
  end
end

def main() -> Void
  workers = (1..4).to_a.map { |i| Task.spawn(&worker, i) }
  alloc = Task.spawn(&allocate, 200)
  GC.start
  puts(workers.map { |t| Task.await(t) }.all? { |n| n > 0 })
  puts(Task.await(alloc) > 0)
end
""", "gc_concurrent", tmp_path)
    for young in ("all", "off"):
        env = vm_environment({"AGENTICA_SCHEDULERS": "4", "AGENTICA_GC_YOUNG": young, "AGENTICA_GC_UNMAP": "off"})
        result = run_vm(program, "--max-heap", "160M", env=env)
        assert result.code == 0, result.stderr
        assert result.stdout.splitlines() == ["true", "true"]

    loop_prog = compile_text("""def main() -> Void
  while true
    GC.start
  end
end
""", "gc_loop", tmp_path)
    stopped = run_vm(loop_prog, "--max-steps", "50", env=vm_environment({"AGENTICA_SCHEDULERS": "2"}))
    assert stopped.code == 1
    assert "RUNTIME-STEP-LIMIT" in stopped.stderr
