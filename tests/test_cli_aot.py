"""The C of the functions marked @Native(pure) through the CLI: `run`, `test` and `compile` build it, cache it and give it
to the VM, which runs it; without it, a program runs as bytecode. tests/test_aot.py has the C, tests/test_vm_aot.py the
VM.

The `aot` trace says what was built and what ran. The C compiler is a script that notes its calls in front of the
system's one, so a case can count the builds.
"""
import json
import os
import re
import sys
from concurrent.futures import ThreadPoolExecutor

import pytest

from tests.agentica_test import TARGET_OS, WINDOWS, cli, host_only, require, run, scaled, tool, vm_environment
from tests.aot_support import SUFFIX
from tests.package_support import Workspace

WRAPPER = """\
import subprocess, sys, time
compiler, log, mode, words = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
if "-o" in words:
    with open(log, "a") as out:
        out.write("built\\n")
    if mode == "fails":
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


class Project:
    def __init__(self, base, source=HEAD + MAIN):
        self.base = base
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
        real = tool("gcc" if WINDOWS else "cc")
        return " ".join([sys.executable, str(self.base / "cc.py"), real, str(self.log), mode, *words])

    def builds(self):
        return len(self.log.read_text().splitlines()) if self.log.exists() else 0

    def run(self, *words, cc=None, **extra):
        """One run of the binary, and its `aot` trace (of this process and of those it started)."""
        self.traces += 1
        folder = self.base / ("trace-%d" % self.traces)
        folder.mkdir()
        variables = {"LOCALAPPDATA" if WINDOWS else "XDG_CACHE_HOME": str(self.cache), "AGENTICA_BUILD_DIR": None,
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


def test_run_compile_and_run_of_the_file_give_the_same_with_kernels(tmp_path):
    project = Project(tmp_path)
    result, trace = project.ok("--aot=off", "main.agc")
    assert (result.stderr, "library" in trace, project.builds()) == ("", False, 0), trace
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


@pytest.mark.parametrize("words", [["--aot=no", "main.agc"], ["--aot=off", "--aot=on", "main.agc"],
                                   ["run", "--aot=no", "--", "x.agcb"],
                                   ["run", "--aot-library", "x", "--", "x.agcb"]])
def test_a_wrong_form_of_the_option_is_a_usage_error(tmp_path, words):
    result, _ = Project(tmp_path).run(*words)
    assert (result.code in (1, 2), result.stdout, "--aot" in result.stderr) == (True, "", True), result


def test_the_test_files_of_the_test_command_run_kernels(tmp_path):
    project = Project(tmp_path)
    project.write(HEAD, "lib.agc")
    (tmp_path / "main.agc").unlink()
    (tmp_path / "test").mkdir()
    for name in ["a", "b"]:
        project.write('import {mixed} from "../lib"\n\ndef test_mixed() -> Result[Void]\n'
                      '  Test.assert(mixed(20_000) == %s, "mixed")\nend\n' % OUTPUT.strip(), "test/%s_test.agc" % name)
    for words, taken in [(["test"], 2), (["test"], 2), (["--aot=off", "test"], 0)]:
        result, trace = project.run(*words)
        assert (result.code, "2 passed, 0 failed" in result.stdout) == (0, True), (result, trace)
        # One run of each file has tests to run.
        assert len(re.findall(r"run entries=[1-9]", trace)) == taken, trace
    # The two differ only in the names of their sources, which are not part of the key.
    assert project.builds() == 1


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
    assert [found["code"] for found in notices(result)] == ["AOT-UNBUILT"]
    # The compiler appears.
    _, trace = project.ok("main.agc")
    assert ran_kernels(trace), trace


def test_a_compiler_that_fails_is_one_notice_and_the_trace_keeps_what_it_said(tmp_path):
    project = Project(tmp_path)
    result, trace = project.ok("--json", "main.agc", cc=project.compiler("fails"))
    assert [found["code"] for found in notices(result)] == ["AOT-UNBUILT"]
    assert "second line" not in result.stderr and "second line of the compiler" in trace, trace
    result, _ = project.ok("--json", "main.agc", cc=project.compiler("fails"))
    assert (result.stderr, project.builds()) == ("", 1)


@pytest.mark.parametrize("flag", ["--deny-native", "--sandbox"])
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


def test_two_builds_at_once_build_once(tmp_path):
    project = Project(tmp_path)
    slow = project.compiler("slow")
    with ThreadPoolExecutor(2) as pool:
        both = list(pool.map(lambda _: project.ok("--no-cache", "main.agc", cc=slow), range(2)))
    assert project.builds() == 1
    assert all(ran_kernels(trace) for _, trace in both), both


@host_only(TARGET_OS == "darwin", "build --exe does not work on macOS")
def test_a_built_file_says_that_it_carries_bytecode(tmp_path):
    project = Project(tmp_path)
    result, _ = project.run("--json", "build", "--exe", "main.agc", "-o", "built")
    assert result.code == 0, result.stderr
    assert [(found["code"], found["range"]["start"]["line"]) for found in notices(result)] == [("BUILD-AOT", 2)]
    assert project.builds() == 0
    project.write(NATIVE.sub("", HEAD) + MAIN)
    result, _ = project.run("--json", "build", "--exe", "main.agc", "-o", "built")
    assert (result.code, result.stderr) == (0, "")


@host_only(WINDOWS or os.geteuid() == 0, "needs a file of another user, and a link to it")
def test_a_library_of_another_user_beside_the_file_is_not_loaded(tmp_path):
    project = Project(tmp_path)
    project.ok("compile", "main.agc", "-o", "out.agcb", output="")
    beside = tmp_path / ("out.agcb" + SUFFIX)
    beside.unlink()
    beside.symlink_to("/bin/sh")
    _, trace = project.ok("run", "--", "out.agcb")
    assert "library refused why=" in trace and "another user" in trace, trace
