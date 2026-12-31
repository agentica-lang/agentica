"""The C of the functions marked @Native(pure) through the CLI: `run`, `test` and `compile` build it, cache it and give it
to the VM, which runs it; without it, a program runs as bytecode. tests/test_aot.py has the C, tests/test_vm_aot.py the
VM.

The `aot` trace says what was built and what ran. The C compiler is a script that notes its calls in front of the
system's one, so a case can count the builds.
"""
import json
import os
import re
import shlex
import shutil
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor

import pytest

from tests.agentica_test import (FIXTURES, ROOT, SKIP_HARNESS, TARGET_OS, WINDOWS, binary, cli, compile_agc, host_only,
                                 require, run, scaled, skip, tool, vm_environment)
from tests.aot_support import BARE, FLAGS, LIBS, SUFFIX
from tests.package_support import Workspace

WRAPPER = """\
import os, subprocess, sys, time
compiler, log, mode, words = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
def note(line):
    with open(log, "a") as out:
        out.write(line + "\\n")
note("called")
if mode == "mute" and "--version" in words:
    note("asked")
    sys.exit(1)
if "-o" in words:
    note("built")
    if mode == "fails" or os.path.exists(log + ".broken"):
        sys.exit("kernels.c:1:1: error: first\\nsecond line of the compiler")
    if mode == "slow":
        time.sleep(1.5)
sys.exit(subprocess.run([compiler, *words]).returncode)
"""

HEAD = """\
@Native(pure)
def mixed(n: Int) -> Int
  total = 0
  for i in 1...n
    total += i * i % 7
    if i % 1000 == 0
      Task.pass()
    end
  end

  total
end

"""
MAIN = "def main() -> Void\n  puts(mixed(20_000))\nend\n"
OUTPUT = "%d\n" % sum(i * i % 7 for i in range(1, 20000))
NATIVE = re.compile(r"@Native\(pure\)\n")
CACHE_VARIABLE = "LOCALAPPDATA" if WINDOWS else "XDG_CACHE_HOME"


CC = "gcc" if WINDOWS else "cc"


class Project:
    def __init__(self, base, source=HEAD + MAIN, compiler=CC):
        self.base = base
        self.cc = compiler
        self.cache = base / "cache"
        self.log = base / "compiler.log"
        self.traces = 0
        (base / "cc.py").write_text(WRAPPER, encoding="utf-8")
        self.write(source)

    def write(self, source, name="main.agc"):
        (self.base / name).write_text(source, encoding="utf-8", newline="\n")

    def compiler(self, mode="builds", *words):
        """The CC of the wrapper, with `words` after the compiler's own."""
        require(" " not in sys.executable + str(self.base), "CC is split at spaces, so no path may have one")
        real = tool(self.cc)
        if " " in real:
            real = self.cc
        return " ".join([sys.executable, str(self.base / "cc.py"), real, str(self.log), mode, *words])

    def calls(self, kind):
        return self.log.read_text().splitlines().count(kind) if self.log.exists() else 0

    def builds(self):
        return self.calls("built")

    def test_files(self):
        """A module with a marked function, and two test files that call it."""
        self.write(HEAD, "lib.agc")
        (self.base / "main.agc").unlink()
        (self.base / "test").mkdir()
        for name in ["a", "b"]:
            self.write('import {mixed} from "../lib"\n\ndef test_mixed() -> Result[Void]\n'
                       '  Test.assert(mixed(20_000) == %s, "mixed")\nend\n' % OUTPUT.strip(), "test/%s_test.agc" % name)

    def run(self, *words, cc=None, **extra):
        """One run of the binary, and its `aot` trace (of this process and of those it started)."""
        self.traces += 1
        folder = self.base / ("trace-%d" % self.traces)
        folder.mkdir()
        variables = {CACHE_VARIABLE: str(self.cache), "AGENTICA_BUILD_DIR": None,
                     "AGENTICA_PATH": "", "CC": cc if cc is not None else self.compiler(), "AGENTICA_VM_TRACE": "aot",
                     "AGENTICA_VM_TRACE_FILE": str(folder / "{pid}.log"), **extra}
        result = run(cli() + list(words), cwd=self.base, env=vm_environment(variables), timeout=scaled(120))
        return result, "".join(path.read_text(encoding="utf-8") for path in sorted(folder.iterdir()))

    def ok(self, *words, output=OUTPUT, **options):
        result, trace = self.run(*words, **options)
        assert (result.code, result.stdout) == (0, output), (result, trace)
        return result, trace


def ran_kernels(trace):
    return "library taken" in trace and re.search(r"run entries=[1-9]", trace) is not None


def notices(result):
    return [json.loads(line) for line in result.stderr.splitlines()]


def codes(result):
    return [found["code"] for found in notices(result)]


@pytest.mark.parametrize("compiler", ["gcc", "clang"] if WINDOWS else [CC])
def test_run_compile_and_run_of_the_file_give_the_same_with_kernels(tmp_path, compiler):
    if compiler == "clang" and shutil.which(compiler) is None:
        skip(SKIP_HARNESS, "this Windows has no clang")
    project = Project(tmp_path, compiler=compiler)
    result, trace = project.ok("--aot=off", "main.agc")
    assert (result.stderr, "library" in trace, project.builds()) == ("", False, 0), trace
    result, _ = project.ok("compile", "main.agc", output="compiled main.agc\n")
    assert result.stderr == "native: main.agc: 1 of 1 marked functions compiled\n"
    result, trace = project.ok("main.agc")
    assert (result.stderr, ran_kernels(trace), project.builds()) == ("", True, 1), trace

    result, _ = project.ok("compile", "main.agc", "-o", "out.agcb", output="")
    assert result.stderr == "native: 1 of 1 marked functions compiled\n"
    assert (tmp_path / ("out.agcb" + SUFFIX)).is_file()
    result, trace = project.ok("run", "--", "out.agcb")
    assert (result.stderr, ran_kernels(trace)) == ("", True), trace
    _, trace = project.ok("run", "--aot=off", "--", "out.agcb")
    assert "library" not in trace, trace
    assert project.builds() == 1


def shown(name, *words):
    """What a tool of the system says, in English."""
    result = run([tool(name), *words], env={**os.environ, "LC_ALL": "C"})
    assert result.code == 0, result
    return result.stdout


def writable_sections(library):
    """The names of the sections of a PE file that can be written and hold something."""
    said = shown("objdump", "-h", library)
    rows = re.findall(r"^ *\d+ (\S+) +([0-9a-f]+) .*\n +(.*)$", said, re.M)
    assert ".text" in {name for name, _, _ in rows}, said
    return {name for name, size, flags in rows if "ALLOC" in flags and "READONLY" not in flags and int(size, 16)}


def needs_of_a_loader(library):
    """What a library has that only a loader can give it: relocations, imports and writable data, as the tools say it."""
    if WINDOWS:
        said = shown("objdump", "-p", library)
        found = re.findall(r"^\s*DLL Name: .*|^\s*reloc .*\](?! ABSOLUTE).*", said, re.M)
        # GNU ld keeps the section of the imports with an empty table.
        return found + sorted(writable_sections(library) - (set() if found else {".idata"}))
    if TARGET_OS == "darwin":
        # A relocation needs a segment that can be written.
        segments = re.findall(r"segname (\S+)\n(?:.*\n){4} +maxprot \S+\n +initprot (\S+)", shown("otool", "-l", library))
        assert "__TEXT" in dict(segments), segments
        return ["%s %s" % one for one in segments if int(one[1], 16) & 2] + shown("nm", "-u", library).split()
    said = shown("readelf", "-rSW", "--dyn-syms", library)
    sections = re.findall(r"^ *\[ *\d+\] (\S+) +(\S+) +\S+ \S+ ([0-9a-f]+) \S+ +(\w*W\w*) ", said, re.M)
    assert ".dynamic" in {name for name, *_ in sections}, said
    relocations = re.findall(r"^[0-9a-f]{12,} .*", said, re.M)
    # GNU ld for ARM reserves 32 bytes that nothing uses. lld fills a page up with .relro_padding.
    reserved = sum(int(size, 16) for name, _, size, _ in sections if name in (".got", ".got.plt")) <= 32
    empty = {".dynamic", ".relro_padding", *([".got", ".got.plt"] if reserved else [])}
    return relocations + re.findall(r".* UND +\S+.*", said) + [name for name, _, size, _ in sections
                                                              if name not in empty and int(size, 16)]


NEEDY = """\
#include <stdlib.h>
int one = 1;
int *table[] = {&one, &one};
void *wanted(void) { return malloc((size_t)one); }
"""
# One item that the tools show for each need. On macOS the writable segment stands for the relocations too.
NEEDS = ["DLL Name: ", " DIR64", ".data"] if WINDOWS else ["_malloc", "__DATA"] if TARGET_OS == "darwin" else [
    " UND malloc", " R_", ".data"]


def test_the_needs_of_a_library_are_found(tmp_path):
    """The check of the next test sees each kind in a library that has them all."""
    (tmp_path / "needy.c").write_text(NEEDY, encoding="utf-8")
    library = tmp_path / ("needy" + SUFFIX)
    made = run([tool(CC), "-shared", *([] if WINDOWS else ["-fPIC"]), "-o", library, tmp_path / "needy.c"])
    assert made.code == 0, made.stderr
    found = needs_of_a_loader(library)
    assert [need for need in NEEDS if not any(need in one for one in found)] == [], found


@pytest.mark.parametrize("name", ["gcc"] if WINDOWS else ["gcc", "clang"])
def test_the_library_needs_nothing_of_a_loader(tmp_path, name):
    project = Project(tmp_path, BARE, name)
    project.ok("compile", "main.agc", "-o", "out.agcb", output="")
    assert needs_of_a_loader(tmp_path / ("out.agcb" + SUFFIX)) == []
    bytecode, _ = project.run("run", "--aot=off", "--", "out.agcb")
    assert (bytecode.code, bytecode.stdout.count("\n")) == (0, 4), bytecode
    _, trace = project.ok("run", "--", "out.agcb", output=bytecode.stdout)
    assert ran_kernels(trace) and "give_ups=0" in trace, trace


KERNEL = """\
#define AGC_AOT_GENERATED
#include "agentica_aot.h"

static agc_aot_status enter(agc_aot_call *call, agc_aot_value *registers) {
  call->result = registers[0];
  return AGC_AOT_RETURN;
}
static const uint32_t points[] = {0};
AGC_AOT_EXPORT const agc_aot_library agentica_aot = {AGC_AOT_VERSION, sizeof(agc_aot_value), 1, {0}, {{0, 0}}};
AGC_AOT_EXPORT void agentica_aot_fill(agc_aot_function *to, uint32_t count) {
  if (count == 1) agc_aot_row(to, points, 1, enter);
}
"""
# Mach-O says only that a segment can be written.
TABLE, IMPORT = (["relocations, imports or writable"] * 2 if TARGET_OS == "darwin"
                 else ["it has relocations", "it has imports"])
POINTERS = "AGC_AOT_EXPORT const uint32_t *const table[] = {points, points};\n"
# What is added to KERNEL or replaced in it, the reason, and the flags of the compiler.
REFUSED = {
    "table": (POINTERS, TABLE),
    "variable": ("AGC_AOT_EXPORT int variable = 1;\n", "writable"),
    "zero": ("AGC_AOT_EXPORT int zero;\n", "writable"),
    "import": ("int puts(const char *text);\nAGC_AOT_EXPORT int import(void) { return puts(\"\"); }\n", IMPORT,
               *(["-lmsvcrt"] if WINDOWS else [])),
    "contract": (("{AGC_AOT_VERSION,", "{AGC_AOT_VERSION + 1,"), "another contract"),
    "no_table": (("agentica_aot =", "other ="), "no function agentica_aot:"),
    "no_fill": (("void agentica_aot_fill", "void other"), "no function agentica_aot_fill"),
    # A linker may put the constants in the part of the code.
    "data_fill": (("void agentica_aot_fill", "const int agentica_aot_fill = 1;\nAGC_AOT_EXPORT void other"), "not code",
                  *(["-Wl,-z,separate-code"] if TARGET_OS == "linux" else [])),
}
if WINDOWS:
    REFUSED["stripped"] = (POINTERS, "relocations", "-Wl,--disable-reloc-section")


@pytest.mark.parametrize("name", ["gcc"] if WINDOWS else ["gcc", "clang"])
def test_the_front_end_gets_the_image_of_a_library_or_why_it_has_none(tmp_path, name):
    front = compile_agc(FIXTURES / "single-binary" / "front.agc", tmp_path / "front.agcb")

    def built(kind, text, *flags):
        (tmp_path / (kind + ".c")).write_text(text, encoding="utf-8")
        library = tmp_path / (kind + SUFFIX)
        made = run([tool(name), *FLAGS, "-O2", "-I", ROOT / "vm", "-o", library, tmp_path / (kind + ".c"),
                    *flags, *LIBS])
        assert made.code == 0, made.stderr
        return library

    def images(*libraries):
        got = run([binary(), "--front-end", front, "image", *libraries], env=vm_environment())
        assert (got.code, got.stderr) == (0, ""), got
        return got.stdout.splitlines()

    # A library that is searched for in a folder has the path of the folder.
    good = built("good", KERNEL, *([] if WINDOWS else ["-Wl,-rpath,%s" % tmp_path]))
    assert WINDOWS or str(tmp_path).encode() in good.read_bytes()
    copy = shutil.copy(good, tmp_path / ("copy" + SUFFIX))
    first, *others = [*images(good, copy, good), *images(good)]
    # The same bytes from another file and another address, with nothing of this machine in them.
    assert others == [first] * 3
    image = bytes.fromhex(first)
    size, library, fill = struct.unpack_from("=III", image)
    assert (len(image), fill < size, tmp_path.name.encode() in image) == (12 + size, True, False)
    header = (ROOT / "vm" / "agentica_aot.h").read_text(encoding="utf-8")
    version = int(re.search(r"#define AGC_AOT_VERSION (\d+)", header)[1])
    assert struct.unpack_from("=III", image, 12 + library) == (version, 16, 1)

    text, folder, cut = (tmp_path / (kind + SUFFIX) for kind in ["text", "folder", "cut"])
    text.write_text("no library\n")
    folder.mkdir()
    cut.write_bytes(good.read_bytes()[:-good.stat().st_size // 2])
    refused = [(built(kind, KERNEL.replace(*change) if isinstance(change, tuple) else KERNEL + change, *flags), why)
               for kind, (change, why, *flags) in REFUSED.items()]
    refused += [(path, "") for path in [text, folder, tmp_path / ("missing" + SUFFIX)]]
    refused.append((cut, "not a whole library" if TARGET_OS == "linux" else ""))
    for (path, why), line in zip(refused, images(*(path for path, _ in refused)), strict=True):
        assert re.match("error: .*(%s)" % why, line), (path, line)


# A repeated option is the mistake that it is for the other options, with their exit code.
@pytest.mark.parametrize("words, code", [(["--aot=no", "main.agc"], 2), (["--aot", "off", "main.agc"], 2),
                                         (["--aot=off", "--aot=on", "main.agc"], 1),
                                         (["run", "--aot=no", "--", "x.agcb"], 2),
                                         (["run", "--aot-library", "x", "--", "x.agcb"], 2)])
def test_a_wrong_form_of_the_option_is_a_usage_error(tmp_path, words, code):
    result, _ = Project(tmp_path).run(*words)
    assert (result.code, result.stdout, "--aot" in result.stderr) == (code, "", True), result


def test_the_test_files_of_the_test_command_run_kernels(tmp_path):
    project = Project(tmp_path)
    project.test_files()
    for words, taken in [(["--aot=off", "test"], 0), (["test"], 2), (["test"], 2)]:
        result, trace = project.run(*words)
        assert (result.code, "2 passed, 0 failed" in result.stdout) == (0, True), (result, trace)
        # One run of each file has tests to run.
        assert len(re.findall(r"run entries=[1-9]", trace)) == taken, trace
    # The two differ only in the names of their sources, which are not part of the key.
    assert project.builds() == 1


@pytest.mark.parametrize("words, mode, builds, asked", [(["test"], "fails", 2, 0), (["test"], "mute", 0, 1),
                                                        (["--deny-net", "test"], "builds", 0, 0)])
def test_several_test_files_give_one_notice(tmp_path, words, mode, builds, asked):
    project = Project(tmp_path)
    project.test_files()
    result, trace = project.run(*words, cc=project.compiler(mode))
    assert (result.code, "2 passed, 0 failed" in result.stdout) == (0, True), (result, trace)
    assert (result.stderr.count("\n"), "run as bytecode" in result.stderr) == (1, True), result.stderr
    assert (project.builds(), project.calls("asked")) == (builds, asked), trace


def test_the_library_is_built_once_and_again_when_what_it_is_made_of_changes(tmp_path):
    project = Project(tmp_path)

    def built(count, *words, source=None, cc=None, output=OUTPUT):
        if source:
            project.write(source)
        _, trace = project.ok(*words, "main.agc", cc=cc, output=output)
        assert (project.builds(), ran_kernels(trace)) == (count, True), trace
        return trace

    first = built(1)
    built(1)
    built(1, "--no-cache")
    built(1, source="# A comment.\n" + HEAD + MAIN)
    built(2, source=HEAD.replace("i * i % 7", "i * i % 5") + MAIN,
          output="%d\n" % sum(i * i % 5 for i in range(1, 20000)))
    other = "@Native(pure)\ndef other(n: Int) -> Int\n  for i in 0...n\n    return i\n  end\n  0\nend\n\n"
    built(3, source=HEAD + other + MAIN)
    built(4, source=HEAD + MAIN, cc=project.compiler("builds", "-DOTHER_FLAG"))

    library = re.search(r"built (.+)", first)[1]
    with open(library, "r+b") as out:
        out.truncate(100)
    built(5)


def test_a_mark_that_is_removed_takes_the_library_of_the_file_away(tmp_path):
    project = Project(tmp_path)
    beside = tmp_path / ("out.agcb" + SUFFIX)
    compile_words = ["compile", "main.agc", "-o", "out.agcb"]
    project.ok(*compile_words, output="")
    assert beside.is_file()
    project.ok("--aot=off", *compile_words, output="")
    assert not beside.exists()
    project.ok(*compile_words, output="")
    assert beside.is_file()
    project.write(NATIVE.sub("", HEAD) + MAIN)
    built = project.builds()
    result, _ = project.ok(*compile_words, output="")
    assert (result.stderr, beside.exists(), project.builds()) == ("", False, built)
    _, trace = project.ok("run", "--", "out.agcb")
    assert "library" not in trace, trace


def test_without_a_compiler_a_program_runs_as_bytecode_with_one_notice(tmp_path):
    project = Project(tmp_path)
    missing = str(tmp_path / "no-compiler")
    result, _ = project.ok("--json", "main.agc", cc=missing)
    assert [(found["code"], found["warning"]) for found in notices(result)] == [("AOT-UNBUILT", True)]
    result, trace = project.ok("--json", "main.agc", cc=missing)
    assert (result.stderr, "library" in trace) == ("", False)
    result, _ = project.ok("--json", "compile", "main.agc", "-o", "out.agcb", cc=missing, output="")
    assert codes(result) == ["AOT-UNBUILT"]


@host_only(WINDOWS, "needs a script that runs as a command")
def test_a_compiler_that_appears_where_there_was_none_is_taken(tmp_path):
    project = Project(tmp_path)
    compiler = tmp_path / "later-compiler"
    result, _ = project.ok("--json", "main.agc", cc=str(compiler))
    assert codes(result) == ["AOT-UNBUILT"]
    compiler.write_text('#!/bin/sh\nexec %s "$@"\n' % shlex.quote(tool("cc")), encoding="utf-8")
    compiler.chmod(0o755)
    result, trace = project.ok("main.agc", cc=str(compiler))
    assert (result.stderr, ran_kernels(trace)) == ("", True), trace


def test_a_build_that_failed_is_tried_again_on_each_run(tmp_path):
    project = Project(tmp_path)
    broken = tmp_path / (project.log.name + ".broken")
    broken.touch()
    for _ in range(2):
        result, trace = project.ok("--json", "main.agc")
        assert codes(result) == ["AOT-UNBUILT"]
        assert "second line" not in result.stderr and "second line of the compiler" in trace, trace
    broken.unlink()
    result, trace = project.ok("main.agc")
    assert (result.stderr, ran_kernels(trace), project.builds()) == ("", True, 3), trace


def test_a_cache_folder_that_cannot_be_used_is_tried_again_on_each_run(tmp_path):
    project = Project(tmp_path)
    (tmp_path / "file").touch()
    for _ in range(2):
        result, _ = project.ok("--json", "main.agc", **{CACHE_VARIABLE: str(tmp_path / "file")})
        assert codes(result) == ["AOT-UNBUILT"]
    _, trace = project.ok("main.agc")
    assert ran_kernels(trace), trace


def test_an_entry_of_the_library_cache_that_no_compile_took_for_a_month_is_removed(tmp_path):
    project = Project(tmp_path)

    def entries():
        return {path for path in project.cache.rglob("aot-build/*") if path.is_dir()}

    def age():
        for path in entries():
            os.utime(path, (time.time() - 31 * 86400,) * 2)

    def build(modulus):
        project.write(HEAD.replace("% 7", "%% %d" % modulus) + MAIN)
        project.ok("--no-cache", "main.agc", output="%d\n" % sum(i * i % modulus for i in range(1, 20000)))

    build(7)
    first = entries()
    age()
    build(7)
    build(5)
    assert first < entries() and len(entries()) == 2
    age()
    build(3)
    assert len(entries()) == 1 and not first & entries()


@pytest.mark.parametrize("flag", ["--deny-native", "--deny-net", "--sandbox"])
def test_a_deny_flag_builds_and_loads_nothing(tmp_path, flag):
    project = Project(tmp_path)
    result, trace = project.ok("--json", flag, "main.agc")
    assert [found["code"] for found in notices(result)] == ["AOT-DENIED"]
    assert "library" not in trace and project.builds() == 0, trace
    project.ok(flag, "compile", "main.agc", "-o", "out.agcb", output="")
    assert not (tmp_path / ("out.agcb" + SUFFIX)).exists() and project.builds() == 0

    project.ok("compile", "main.agc", "-o", "out.agcb", output="")
    _, trace = project.ok("run", flag, "--", "out.agcb")
    assert "library refused why=" in trace and "native code is denied" in trace, trace
    # The run that was denied does not keep a later one from building.
    _, trace = project.ok("main.agc")
    assert ran_kernels(trace), trace


def test_check_builds_nothing_and_says_nothing(tmp_path):
    project = Project(tmp_path)
    project.write(HEAD + "@Native(pure)\ndef words(n: Int) -> Int = [n].size\n\n" + MAIN)
    result, trace = project.ok("--json", "check", "main.agc", output='{"ok":true}\n')
    assert (result.stderr, trace, project.builds()) == ("", "", 0)


def test_a_function_with_no_c_is_a_notice_in_the_files_of_the_user(tmp_path):
    ws = Workspace(tmp_path)
    refused = "@Native(pure)\ndef %s(n: Int) -> Int = [n].size\n"
    ws.add_package("far", "https://example.test/owner/far.git", {"far.agc": refused % "far"})
    near = tmp_path / "near"
    near.mkdir()
    (near / "near.agc").write_text(refused % "near", encoding="utf-8")
    (near / "agentica.toml").write_text('name = "near"\n', encoding="utf-8")
    ws.locked.append({"name": "near", "path": "../near"})
    ws.write_manifest({"far": {"git": "https://example.test/owner/far.git", "tag": "v1.0.0"},
                       "near": {"path": "../near"}})
    ws.write_lock()
    project = Project(ws.project, 'import {far} from "pkg/far/far"\nimport {near} from "pkg/near/near"\n\n'
                      "@Native(pure)\ndef own(n: Int) -> Int = [n].size\n\n"
                      "def main() -> Void\n  puts(far(1) + near(2) + own(3))\nend\n")
    result, trace = project.ok("--json", "main.agc", output="3\n")
    found = notices(result)
    assert {found["code"] for found in found} == {"AOT-UNSUPPORTED"}, result.stderr
    assert sorted((os.path.basename(one["file"]), one["range"]["start"]["line"]) for one in found) == [
        ("main.agc", 5), ("near.agc", 2)], result.stderr
    assert re.search(r"refused pkg/far@[^ ]*far\.agc:2 ", trace), trace
    result, _ = project.ok("--json", "main.agc", output="3\n")
    assert result.stderr == ""


def test_marks_of_a_fetched_package_alone_give_no_notice(tmp_path):
    ws = Workspace(tmp_path)
    ws.add_package("far", "https://example.test/owner/far.git", {"far.agc": HEAD})
    ws.write_manifest({"far": {"git": "https://example.test/owner/far.git", "tag": "v1.0.0"}})
    ws.write_lock()
    project = Project(ws.project, 'import {mixed} from "pkg/far/far"\n\n' + MAIN)
    compile_words = ["compile", "main.agc", "-o", "out.agcb"]
    missing = str(tmp_path / "no-compiler")
    for words, output, cc in [(["main.agc"], OUTPUT, None), (compile_words, "", None),
                              (["--deny-net", "main.agc"], OUTPUT, None),
                              (["--no-cache", "main.agc"], OUTPUT, missing), (compile_words, "", missing)]:
        result, trace = project.ok(*words, output=output, cc=cc)
        assert result.stderr == "", (words, trace)
    # The package comes from the kept code of its files.
    project.write('import {mixed} from "pkg/far/far"\n\n# More.\n' + MAIN)
    result, trace = project.ok("main.agc")
    assert (result.stderr, ran_kernels(trace), project.builds()) == ("", True, 1), trace
    # A compiler that fails costs a build at each start, so that is said.
    result, _ = project.ok("--json", "--no-cache", "main.agc", cc=project.compiler("fails"))
    assert codes(result) == ["AOT-UNBUILT"]
    for flags, mode, said in ([], "builds", []), (["--deny-net"], "builds", []), ([], "fails", ["BUILD-AOT"]):
        result, _ = project.run(*flags, "--json", "build", "--exe", "main.agc", "-o", "built", cc=project.compiler(mode))
        assert (result.code, codes(result)) == (0, said), result


COUNT_OF = """def count_of(xs: List[Int], x: Int) -> Int
  n = 0
  for i in 0...xs.length
    if xs[i] == x
      n += 1
    end
  end

  n
end
"""


def test_the_marked_one_of_two_functions_with_one_name_and_one_code_has_the_kernel(tmp_path):
    """The bytecode of the two is the same, also when their types are not."""
    project = Project(tmp_path, """import Words from "words"
import Hot from "hot"

def main() -> Void
  puts(Words.count_of([WORDS], WORD) + Hot.count_of([4, 5, 4], 4))
end
""")
    main = (tmp_path / "main.agc").read_text("utf-8")
    texts, mark = COUNT_OF.replace("Int]", "String]").replace("x: Int", "x: String"), "@Native(pure)\n"
    for words, hot, values, function in [
            (texts, mark + COUNT_OF, ('"a", "b"', '"a"'), "@3::"), (COUNT_OF, mark + COUNT_OF, ("1, 2", "1"), "@3::"),
            (mark + COUNT_OF, COUNT_OF, ("1, 2", "1"), "@2::")]:
        project.write(words, "words.agc")
        project.write(hot, "hot.agc")
        project.write(main.replace("WORDS", values[0]).replace("WORD", values[1]))
        for cache in ([], ["--no-cache"]):
            _, trace = project.ok(*cache, "main.agc", output="3\n")
            assert re.search(r"run entries=1 .*give_ups=0 .*function=%scount_of" % function, trace), trace
    assert project.builds() == 2


def test_a_function_whose_name_has_the_hash_of_a_marked_one_leaves_it_the_kernel(tmp_path):
    """The library finds a function by a hash of its name, which `saaaban` and `avwzaqa` share."""
    texts = [COUNT_OF.replace("count_of", name) for name in ("saaaban", "avwzaqa")]
    main = "\ndef main() -> Void\n  puts(saaaban([1], 1) + avwzaqa([4, 5, 4], 4))\nend\n"
    project = Project(tmp_path, texts[0] + "\n@Native(pure)\n" + texts[1] + main)
    _, trace = project.ok("main.agc", output="3\n")
    assert re.search(r"run entries=1 .*give_ups=0 .*function=avwzaqa", trace), trace


def test_two_builds_at_once_build_once(tmp_path):
    project = Project(tmp_path)
    slow = project.compiler("slow")
    with ThreadPoolExecutor(2) as pool:
        both = list(pool.map(lambda _: project.ok("--no-cache", "main.agc", cc=slow), range(2)))
    assert project.builds() == 1
    assert all(ran_kernels(trace) for _, trace in both), both


def test_compile_of_several_files_names_each_in_a_notice_of_the_program(tmp_path):
    project = Project(tmp_path)
    project.write(HEAD + MAIN, "other.agc")
    result, _ = project.run("--json", "compile", "main.agc", "other.agc", cc=project.compiler("fails"))
    found = [(notice["code"], os.path.basename(notice["file"])) for notice in notices(result)]
    assert (result.code, found) == (0, [("AOT-UNBUILT", "main.agc"), ("AOT-UNBUILT", "other.agc")]), result


@host_only(WINDOWS or os.geteuid() == 0, "needs a folder that takes no new file")
def test_compile_says_that_the_library_of_an_earlier_one_stays(tmp_path):
    project = Project(tmp_path)
    (tmp_path / "out").mkdir()
    words = ["--json", "compile", "main.agc", "-o", "out/main.agcb"]
    project.ok(*words, output="")
    (tmp_path / "out").chmod(0o555)
    try:
        # The library that stays is that of this program.
        result, _ = project.ok(*words, output="")
        assert result.stderr == ""
        result, _ = project.ok("--aot=off", *words, output="")
        assert codes(result) == ["AOT-UNBUILT"]
        project.write(HEAD.replace("% 7", "% 5") + MAIN)
        result, _ = project.ok(*words, output="")
        assert codes(result) == ["AOT-UNBUILT"]
    finally:
        (tmp_path / "out").chmod(0o755)


@host_only(WINDOWS, "a symbolic link")
def test_compile_through_a_link_puts_the_library_beside_the_file_it_leads_to(tmp_path):
    project = Project(tmp_path)
    (tmp_path / "real").mkdir()
    (tmp_path / "out.agcb").symlink_to(tmp_path / "real" / "out.agcb")
    project.ok("compile", "main.agc", "-o", "out.agcb", output="")
    assert (tmp_path / "real" / ("out.agcb" + SUFFIX)).is_file()
    assert not (tmp_path / ("out.agcb" + SUFFIX)).exists()
    _, trace = project.ok("run", "--", "out.agcb")
    assert ran_kernels(trace), trace


@host_only(WINDOWS, "a symbolic link")
def test_a_link_beside_the_file_is_not_loaded(tmp_path):
    project = Project(tmp_path)
    project.ok("compile", "main.agc", "-o", "out.agcb", output="")
    beside = tmp_path / ("out.agcb" + SUFFIX)
    beside.rename(tmp_path / "kept")
    beside.symlink_to(tmp_path / "kept")
    _, trace = project.ok("run", "--", "out.agcb")
    assert 'library refused why="it is not a regular file"' in trace, trace
