"""The vendored libgc spins with a CPU hint before it sleeps on a contended lock (#2175).

Up to 8.2.12, libgc's spin loop held only a compiler barrier, which clang drops, so `GC_generic_lock` held no hint and
allocating tasks woke each other through futexes. The Linux and macOS vendored build compiles the pinned bdwgc's
extra/gc.c as is, and from 27835746 it spins with `SPIN_HINT`. Windows builds release-8_2, whose locks there are
critical sections without that spin. The case reads the built binary; `make vendored-test` runs it on the vendored
link.
"""
import os
import platform
import re
import subprocess
import sys

import pytest

from tests.agentica_test import ROOT, tool, vm_binary, SKIP_BUILD, SKIP_HOST_ONLY, host_only, skip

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
        skip(SKIP_BUILD, "this binary links the system libgc (AGENTICA_GC=system), not the pinned bdwgc")
    instructions = lock_instructions(vm)
    assert instructions, "GC_generic_lock is not in %s (stripped, or libgc renamed it)" % vm
    assert hint in instructions, (
        "GC_generic_lock has no %s: its spin has no CPU hint (is the bdwgc pin older than 27835746?)" % hint)


@host_only(os.name != "posix", "runs make with a POSIX shell")
def test_windows_builds_the_release_8_2_checkout_and_the_others_master():
    """mk/vm.mk picks bdwgc-windows for VM_OS=Windows_NT (docs/vm/10-dependencies-and-platforms.md §10)."""
    for os_name, checkout in (("Windows_NT", "bdwgc-windows"), ("", "bdwgc")):
        made = subprocess.run(["make", "-s", "--no-print-directory", "vm-third-party-key", "AGENTICA_GC=vendored",
                               f"VM_OS={os_name}"], cwd=ROOT, stdin=subprocess.DEVNULL, capture_output=True,
                              text=True, check=False)
        assert made.returncode == 0, made.stderr
        assert set(re.findall(r"-I vm/third_party/(bdwgc[-\w]*)/include", made.stdout)) == {checkout}
