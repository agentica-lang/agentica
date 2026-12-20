"""The vendored libgc spins with a CPU hint before it sleeps on a contended lock (vm/third_party/gc_build.c, #2175).

clang drops libgc's own spin loop, so without the wrapper `GC_generic_lock` holds no hint and allocating tasks wake
each other through futexes. The case reads the built binary; `make vendored-test` runs it on the vendored link.
"""
import platform
import re
import subprocess
import sys

from tests.agentica_test import (
    SKIP_BUILD, SKIP_HOST_ONLY, compile_text, host_only, run, run_vm, skip, tool, vm_binary, vm_environment,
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


@host_only(sys.platform != "linux", "resident memory comes from /proc/self/status")
def test_the_collector_returns_idle_pages_after_a_peak(tmp_path):
    vm = vm_binary()
    if "no libgc" in run([vm, "--version"], env=vm_environment()).stdout:
        skip(SKIP_BUILD, "the sanitizer build has no collector")
    if any(name.startswith("libgc.") for name in linked_libraries(vm)):
        skip(SKIP_BUILD, "system libgc may lack unmapping support")
    # Keep one string in four so the 4 MiB temporaries cannot reuse the 3 MiB gaps, and build the peak in 12
    # independent batches so a single stale pointer on a conservative scan can pin at most 6 MiB.
    program = compile_text(r"""
def rss() -> Void
  for line in File.read_text("/proc/self/status").unwrap!.split("\n")
    if line.start_with?("VmRSS")
      puts(line)
    end
  end
end

def peak(group: Int) -> List[String]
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
  for i in 1..48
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
        assert int(total) == 24 + 48 * 4194304 + sum(range(1, 49))
        return int(peak.split()[1]), int(end.split()[1])

    peak, end = resident("1")
    assert end < peak * 0.8
    for setting, threshold in ((None, None), ("off", None), ("1", "0")):
        peak, end = resident(setting, threshold)
        assert end > peak * 0.9
