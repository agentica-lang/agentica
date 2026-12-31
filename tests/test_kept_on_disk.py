"""The entries of compiled modules that a run and `compile` keep in `_build/bytecode/` (compiler/io/kept_store.agc),
through the CLI, each compile a process of its own.

The reference is a compile of the whole program: a build folder whose `check` is a file has no check cache, so it has no
entries of modules, and it still keeps the program. That the other took entries is seen in the steps of the front end.
"""
import hashlib
import json
import os
import random
import re
import shutil
import signal
import subprocess
import time

import pytest

from tests.agentica_test import POSIX_PYTHON, WINDOWS, cli, host_only, run, scaled, vm_environment, write_files
from tests.package_support import ws  # noqa: F401
from tests.test_bytecode_cache import ROOT_USER
from tests.test_cli_aot import CACHE_VARIABLE, CC
from tests.test_kept_build import Sources
from tests.test_spec_package_native_build import GUARDED_MAIN, OPTIONAL_TABLE, project
from tests.test_vm_native import NATIVE_CALLS

SHARED = "def one() -> Int = 1\n\n" + "\n".join(
    "def more%d(n: Int) -> Int\n  m = n + %d\n  if m > 10\n    return m * 2\n  end\n\n  m\nend\n" % (n, n)
    for n in range(80))


def modules(count):
    """A program that prints `count`, with that many files over a shared one."""
    files = {"m%d.agc" % n: 'import Shared from "shared"\n\ndef go() -> Int = Shared.one()\n\n%s'
             % SHARED.replace("one", "own") for n in range(count)}
    files["shared.agc"] = SHARED
    files["main.agc"] = "".join('import M%d from "m%d"\n' % (n, n) for n in range(count)) + (
        "\ndef main() -> Void\n  puts([%s].sum)\nend\n" % ", ".join("M%d.go()" % n for n in range(count)))
    return files


class Disk:
    def __init__(self, tmp_path, files, source=None, variables=None):
        self.source = source or tmp_path / "source"
        self.source.mkdir(exist_ok=True)
        write_files(self.source, files)
        self.variables = variables or {}
        self.kept = tmp_path / "kept"
        self.whole = tmp_path / "whole"
        self.whole.mkdir(mode=0o700)
        (self.whole / "check").write_text("", encoding="utf-8")
        self.trace = tmp_path / "trace"

    def environment(self, build, **extra):
        return vm_environment({"AGENTICA_BUILD_DIR": build, **self.variables, **extra})

    def run(self, *words, build=None, command=None, **extra):
        words = words or ("compile", "main.agc")
        return run([*(command or cli()), *words], cwd=self.source, env=self.environment(build or self.kept, **extra))

    def steps(self, *words, **options):
        """The steps of the front end in a run that has to say nothing on stderr."""
        self.trace.unlink(missing_ok=True)
        done = self.run(*words, AGENTICA_VM_TRACE="profile", AGENTICA_VM_TRACE_FILE=self.trace, **options)
        assert (done.code, done.stderr) == (0, "")
        return max(int(steps) for steps in re.findall(r"profile total .*steps=(\d+)", self.trace.read_text("utf-8")))

    def entries(self):
        return {path.name: path.read_bytes() for path in (self.kept / "bytecode").glob("*.mod")}

    def programs(self, build):
        return {path.name: path.read_bytes() for path in (build / "bytecode").glob("*.agcb")}

    def same(self, *words):
        """What a compile says, which has to be what the whole compile says; so has the program that it keeps."""
        found, whole = self.run(*words), self.run(*words, build=self.whole)
        assert (found.code, found.stderr) == (whole.code, whole.stderr)
        assert found.stdout.replace("fresh", "compiled") == whole.stdout.replace("fresh", "compiled")
        assert self.programs(self.kept) == self.programs(self.whole)
        assert not list(self.whole.glob("bytecode/*.mod"))
        return found

    def edit(self, name, old, new):
        path = self.source / name
        path.write_text(path.read_text("utf-8").replace(old, new), encoding="utf-8")


@pytest.fixture
def disk(tmp_path):
    return Disk(tmp_path, modules(3))


def random_edits(tmp_path, seed, rounds):
    """Compiles and checks after random edits; how many compiles took each number of entries of the one before."""
    chance = random.Random(seed)
    disk = Disk(tmp_path, {})
    sources = Sources(disk.source)
    passed = 0
    for _ in range(rounds):
        sources.shuffle(chance)
        checks = chance.choice(((), ("before",), ("after",)))
        if "before" in checks:
            assert disk.run("check", "main.agc") == disk.run("--no-cache", "check", "main.agc"), sources.steps
        passed += disk.same().code == 0
        if "after" in checks:
            assert disk.run("check", "main.agc") == disk.run("--no-cache", "check", "main.agc"), sources.steps
    return passed


def test_edits_keep_the_program_that_a_whole_compile_keeps(tmp_path):
    assert random_edits(tmp_path, 1, 15) > 7


@pytest.mark.slow
@pytest.mark.parametrize("seed", range(2, 8))
def test_many_edits_keep_the_program_that_a_whole_compile_keeps(tmp_path, seed):
    assert random_edits(tmp_path, seed, 150) > 60


def test_an_edit_compiles_one_file_and_writes_one_entry(disk):
    whole = disk.steps(build=disk.whole)
    disk.steps()
    before = disk.entries()
    assert len(before) == 4
    disk.edit("m1.agc", "m * 2", "m * 3")
    assert disk.steps() < whole * 0.7
    after = disk.entries()
    assert before.keys() == after.keys() and sum(before[name] != after[name] for name in before) == 1
    disk.same()
    assert disk.run("main.agc").stdout == "3\n"


def test_no_cache_reads_and_writes_no_entry(disk):
    disk.run("--no-cache", "main.agc")
    assert not disk.kept.exists()
    disk.run()
    before = disk.entries()
    disk.edit("m1.agc", "m * 2", "m * 3")
    assert disk.run("--no-cache", "main.agc").stdout == "3\n"
    assert disk.entries() == before


def forged(data, old, new):
    """The entry with other facts under a right digest."""
    first, key, sizes, body = data.split(b"\n", 3)
    size = int(sizes.split()[1])
    facts = body[:size].replace(old, new)
    body = facts + body[size:]
    sizes = b"sizes %d %s %s %s" % (len(facts), *sizes.split()[2:4], hashlib.sha256(body).hexdigest().encode())
    return b"\n".join((first, key, sizes, body))


def test_a_damaged_entry_is_written_again(disk):
    disk.run()
    good = disk.entries()
    names = sorted(good)
    damages = {"cut": lambda name: good[name][:-1], "empty": lambda name: b"",
               "zeros": lambda name: bytes(len(good[name])), "swapped": lambda name: good[names[names.index(name) - 1]],
               "old": lambda name: good[name].replace(b"agentica-module ", b"agentica-module 9", 1)}
    for damage in damages.values():
        for name in names:
            (disk.kept / "bytecode" / name).write_bytes(damage(name))
        # Another text of the root, so that the program is not read from its own entry.
        disk.edit("main.agc", "end\n", "end\n\n# more\n")
        assert (disk.same().code, disk.entries()) == (0, good)


def test_an_entry_that_makes_the_compile_fail_goes(disk):
    whole, cold = disk.steps(build=disk.whole), disk.steps()

    def again():
        for path in (disk.kept / "bytecode").glob("*.agcb"):
            path.unlink()
        steps = disk.steps()
        assert disk.programs(disk.kept) == disk.programs(disk.whole)
        return steps

    good, fast = disk.entries(), again()
    for name, data in good.items():
        (disk.kept / "bytecode" / name).write_bytes(forged(data, b'"files":["', b'"files":["no'))
    assert disk.entries() != good
    assert again() < whole + fast * 1.05
    assert disk.entries() == {}
    assert again() < cold * 1.02
    assert disk.entries() == good
    assert again() < fast * 1.02


MARKED = {
    "limits.agc": "MODULUS = 7\nNAMES = [1, 2]\n\nstruct Size\n  turns: Int = 9\nend\n",
    "step.agc": """import Limits from "limits"

def next(n: Int, by: Int = Limits.MODULUS) -> Int
  return n / 2 if n % 2 == 0

  n * 3 % by
end

def size() -> Limits.Size = Limits.Size()
""",
    "hot.agc": """import Step from "step"

@Native(pure)
def hot(n: Int) -> Int
  total = 0
  for i in 0...n
    total += Step.next(i) + inner(i)
  end

  total
end

def cold(text: String) -> Int = text.length + Step.size().turns

private

@Native(pure)
def inner(n: Int) -> Int
  helper(n) + 1
end

def helper(n: Int) -> Int
  n * 2
end
""",
    "main.agc": """import Hot from "hot"
import M0 from "m0"

def main() -> Void
  puts(Hot.hot(1000) + Hot.cold("a") + M0.go())
end
""",
}
OTHER = """
@Native(pure)
def other(n: Int) -> Int
  at = 0
  while at < n
    at += 2
  end

  Limits.NAMES.length + at
end
"""
WRONG = """
@Native(pure)
def wrong(text: String) -> Int
  text.length
end
"""
# Edits one after the other: the file, the old text and the new one, and whether there is new C to build.
MARK_EDITS = [
    ("hot.agc", "private\n", "private\n" + WRONG, False),
    ("m0.agc", "m * 2", "m + 2", False),
    ("m0.agc", "m + 2", "m * 2", False),
    ("hot.agc", WRONG, "", False),
    ("main.agc", "1000", "1001", False),
    ("m0.agc", "m * 2", "m * 3", False),
    ("hot.agc", "text.length", "text.length * 2", False),
    ("hot.agc", "import Step", "# A line.\n\nimport Step", False),
    ("hot.agc", "total = 0", "total = 1", True),
    ("step.agc", "n * 3", "n * 5", True),
    ("step.agc", "n * 5", "n * 3", False),
    ("limits.agc", "MODULUS = 7", "MODULUS = 11", True),
    ("limits.agc", "turns: Int = 9", "turns: Int = 8", False),
    # A function that does not fit, in a file that then stays as it is, and that then moves.
    ("step.agc", "\ndef size", OTHER + "\ndef size", False),
    ("m0.agc", "m * 3", "m * 4", False),
    ("step.agc", "\ndef next", "\n# Lower.\n\ndef next", False),
    ("step.agc", "Limits.NAMES.length + at", "at", True),
    # The mark goes away, and comes back for the whole file, with a function that does not fit.
    ("hot.agc", "@Native(pure)\n", "", True),
    ("hot.agc", "# A line.\n", "@Native(pure, file)\n", False),
    ("step.agc", "@Native(pure)\ndef other", "def other", False),
    # One more function before the kernels in the table, and another constant.
    ("limits.agc", "NAMES = [1, 2]", "NAMES = [1, 2, 3]", False),
    ("step.agc", "\ndef next", "\ndef last() -> Int = Limits.NAMES.last\n\ndef next", False),
    ("hot.agc", "@Native(pure, file)\n", "", False),
]


def test_marked_functions_give_what_a_whole_compile_gives(tmp_path):
    variables = {CACHE_VARIABLE: str(tmp_path / "cache"), "CC": CC}
    disk = Disk(tmp_path, {**modules(3), **MARKED}, variables=variables)

    def library(build):
        """What a run says and prints, the library that it takes, which has the digest of its C, and if it built it."""
        disk.trace.write_text("", encoding="utf-8")
        done = disk.run("--json", "main.agc", build=build, AGENTICA_VM_TRACE="aot", AGENTICA_VM_TRACE_FILE=disk.trace)
        lines = re.findall(r"^agc-trace (?:\+\S+ )?aot (.*)$", disk.trace.read_text("utf-8"), re.M)
        told = [line for line in lines if not re.match("built |run ", line)]
        return (done, told), any(line.startswith("built ") for line in lines)

    def compared():
        found, built = library(disk.kept)
        assert found == library(disk.whole)[0]
        assert not found[1] or "library taken" in found[1], found
        assert disk.programs(disk.kept) == disk.programs(disk.whole)
        return found[0], built

    assert compared()[1]
    said = []
    for file, old, new, builds in MARK_EDITS:
        assert old in (disk.source / file).read_text("utf-8")
        disk.edit(file, old, new)
        done, built = compared()
        assert (done.code, built) == (0, builds), (file, old, new)
        said.append([json.loads(line)["range"]["start"]["line"] for line in done.stderr.splitlines()])
    assert [lines for lines in said if lines] == [*[[18]] * 3, [16], [16], [18], *[[14]] * 4]


def test_a_marked_function_changes_nothing_of_what_an_edit_compiles(disk):
    words = ("--aot=off", "main.agc")
    steps = []
    for mark in ("", "@Native(pure)\n"):
        disk.edit("m1.agc", "def own()", mark + "def own()")
        disk.steps(*words)
        assert len(disk.entries()) == 4
        disk.edit("m0.agc", "m * 2", "m * 2 + 0" + " " * len(mark))
        steps.append(disk.steps(*words))
    assert steps[1] < steps[0] * 1.1


def test_an_old_entry_that_no_file_of_the_program_has_goes(disk):
    disk.run()
    folder = disk.kept / "bytecode"
    used = sorted(disk.entries())
    for name in ("old.mod", "new.mod", "old.agcb"):
        (folder / name).write_bytes(b"")
    month = time.time() - 31 * 24 * 3600
    for name in (*used, "old.mod", "old.agcb"):
        os.utime(folder / name, (month, month))
    disk.edit("m1.agc", "m * 2", "m * 3")
    disk.run()
    assert sorted(disk.entries()) == sorted([*used, "new.mod"])
    assert (folder / "old.agcb").exists()


FRONT_END = re.compile(rb"internal/front_end\0([0-9a-f]{64})")


@host_only(WINDOWS or os.uname().sysname == "Darwin", "a changed copy of the binary has no signature there")
def test_another_front_end_of_the_same_size_and_time_takes_no_entry(disk, tmp_path):
    binary = tmp_path / "agentica"
    shutil.copy2(cli()[0], binary)
    before = binary.stat()
    whole = disk.steps(build=disk.whole, command=[str(binary)])
    disk.steps(command=[str(binary)])
    first = disk.entries()
    data = binary.read_bytes()
    at = FRONT_END.search(data).start(1)
    binary.write_bytes(data[:at] + bytes(reversed(data[at:at + 64])) + data[at + 64:])
    os.utime(binary, ns=(before.st_atime_ns, before.st_mtime_ns))
    disk.edit("main.agc", "end\n", "end\n\n# more\n")
    assert disk.steps(command=[str(binary)]) > whole
    second = disk.entries()
    assert first.keys() == second.keys() and all(first[name] != second[name] for name in first)


@host_only(WINDOWS, "folders are made read-only and shared with their mode bits")
@pytest.mark.parametrize("case", ["read-only parent", "read-only folder", "shared folder", "link", "file"])
def test_a_folder_that_cannot_be_used_gives_the_program_and_says_nothing(disk, tmp_path, case):
    folder = disk.kept / "bytecode"
    changed = disk.kept if case == "read-only parent" else folder
    changed.mkdir(parents=True)
    if case == "link":
        folder.rmdir()
        (tmp_path / "other").mkdir()
        folder.symlink_to(tmp_path / "other")
    elif case == "file":
        folder.rmdir()
        folder.write_text("", encoding="utf-8")
    else:
        changed.chmod(0o777 if case == "shared folder" else 0o500)
    try:
        for _ in range(2):
            done = disk.run("main.agc")
            assert (done.code, done.stdout, done.stderr) == (0, "3\n", "")
        assert ROOT_USER or not disk.entries()
    finally:
        changed.chmod(0o700)


def test_compiles_at_the_same_time_leave_good_entries(tmp_path):
    disk = Disk(tmp_path, modules(20))
    command = [*cli(), "compile", "main.agc", "-o"]
    for _ in range(2):
        started = [subprocess.Popen([*command, tmp_path / ("out%d" % n)], cwd=disk.source, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, env=disk.environment(disk.kept)) for n in range(4)]
        for child in started:
            assert (*child.communicate(timeout=scaled(100)), child.returncode) == (b"", b"", 0)
        assert len({(tmp_path / ("out%d" % n)).read_bytes() for n in range(4)}) == 1
        disk.same()
        assert not list(disk.kept.rglob("*.tmp-*"))
        disk.edit("shared.agc", "Int = 1", "Int = 2")
    assert len(disk.entries()) == 21


@host_only(not POSIX_PYTHON or WINDOWS, "SIGINT is a POSIX signal")
def test_a_compile_that_is_stopped_leaves_good_entries(tmp_path):
    disk = Disk(tmp_path, modules(20))
    folder = disk.kept / "bytecode"
    for wanted in (1, 10):
        shutil.rmtree(disk.kept, ignore_errors=True)
        child = subprocess.Popen([*cli(), "compile", "main.agc"], cwd=disk.source, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, env=disk.environment(disk.kept))
        while child.poll() is None and len(list(folder.glob("*.mod"))) < wanted:
            time.sleep(0.0005)
        child.send_signal(signal.SIGINT)
        assert child.communicate(timeout=scaled(30))[1] == b""
        disk.same()
        assert len(disk.entries()) == 21


def test_a_part_of_the_entries_is_completed(disk):
    disk.run()
    good = disk.entries()
    folder = disk.kept / "bytecode"
    for path in [*folder.glob("*.agcb"), *(folder / name for name in sorted(good)[:2])]:
        path.unlink()
    (folder / "0123.agcb.tmp-").write_bytes(b"half")
    disk.same()
    assert disk.entries() == good


@host_only(not POSIX_PYTHON or WINDOWS, "a full disk is a limit on the size of a file (RLIMIT_FSIZE)")
def test_a_full_disk_gives_the_program_and_says_nothing(disk):
    import resource

    def full():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (3000, 3000))

    done = subprocess.run([*cli(), "main.agc"], cwd=disk.source, env=disk.environment(disk.kept), preexec_fn=full,
                          capture_output=True, timeout=scaled(60))
    assert (done.returncode, done.stdout, done.stderr) == (0, b"3\n", b"")
    assert disk.entries() == {} and not list(disk.kept.rglob("*.tmp-*"))
    disk.same()
    assert len(disk.entries()) == 4


def test_a_program_that_does_not_compile_makes_no_build_folder(disk):
    disk.edit("main.agc", "puts(", "missing(")
    done = disk.run("main.agc", build="")
    assert done.code == 1 and "CHECK-UNKNOWN-NAME" in done.stderr
    assert not (disk.source / "_build").exists()


def written(disk):
    return {path: path.stat().st_mtime_ns for ending in ("mod", "chk") for path in disk.kept.rglob("*." + ending)}


def test_two_projects_with_one_build_folder_keep_their_own_entries(tmp_path):
    main = 'import Shared from "../../shared"\n\ndef main() -> Void\n  puts(Shared.one())\nend\n'
    projects = []
    for name, manifest in (("one", 'name = "one"\n'), ("two", 'name = "two"\n\n[style]\nmax_line_width = 100\n')):
        (tmp_path / name).mkdir()
        projects.append(Disk(tmp_path / name, {"main.agc": main, "agentica.toml": manifest}))
        projects[-1].kept = tmp_path / "kept"
    (tmp_path / "shared.agc").write_text(SHARED, encoding="utf-8")
    for disk in projects:
        assert disk.run("main.agc").stdout == "1\n"
    kept = written(disk)
    assert len(disk.entries()) == 2
    for disk in projects:
        disk.edit("main.agc", "end\n", "end\n\n# more\n")
        assert disk.run("main.agc").stdout == "1\n"
        assert written(disk) == kept


def test_a_file_of_more_than_a_mebibyte_is_taken(tmp_path):
    large = SHARED + "\n" + ("# " + "x" * 98 + "\n") * 11_000
    disk = Disk(tmp_path, modules(1) | {"shared.agc": large})
    disk.run()
    kept = written(disk)
    assert len(kept) == 4
    disk.edit("main.agc", "end\n", "end\n\n# more\n")
    assert disk.same().code == 0
    assert written(disk) == kept


@NATIVE_CALLS
def test_the_library_of_native_load_is_the_one_of_this_run(ws, tmp_path):  # noqa: F811
    """`uses` opens the library that the manifest names, by a path that a flag, the policy and the compiler change."""
    project(ws, table=OPTIONAL_TABLE)
    uses = GUARDED_MAIN.replace("def main() -> Void", "def go() -> Void")
    main = 'import Uses from "uses"\n\ndef main() -> Void\n  Uses.go()\nend\n'
    disk = Disk(tmp_path, {"uses.agc": uses, "main.agc": main}, ws.project,
                {"AGENTICA_PATH": "", **ws.cache_variables})
    disk.run("main.agc")
    plain, off = ("main.agc",), "without adder\n"
    for words, extra, out in ((plain, {}, "42\n"), (("--sandbox", *plain), {}, ""), (plain, {}, "42\n"),
                              (("--native-prebuilt-only", *plain), {}, off), (plain, {"CC": "no-such-cc"}, off)):
        disk.variables |= extra
        (disk.source / "main.agc").write_text(main + "# %s %s\n" % (words, extra), encoding="utf-8")
        assert disk.same(*words).stdout == out, words
    assert disk.entries() == {}
