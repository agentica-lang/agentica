"""tools/ci_systems.py, tools/probe.py and tools/ci_changes.py: the systems that platforms.yml and probe.yml pick, the
values a probe accepts (probe.yml passes them straight from the dispatch inputs), and the `changes` job of ci.yml; and
tools/step_watch.py, the wrapper of the static check steps (its dump of a slow command, its exit code and signals)."""
import ast
import contextlib
import importlib.util
import json
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest

from tests.agentica_test import ROOT


def load_tool(name):
    spec = importlib.util.spec_from_file_location(f"agentica_{name}", ROOT / "tools" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


systems = load_tool("ci_systems")
probe = load_tool("probe")
changes = load_tool("ci_changes")


def names(picked):
    return [s["platform"] for s in picked]


def test_platforms_runs_what_the_event_and_the_tested_trees_say():
    four = [name for name in systems.NAMES if name != "macos-x86_64"]
    assert names(systems.platforms("workflow_dispatch")) == systems.NAMES
    assert names(systems.platforms("pull_request", needed=True)) == four
    assert systems.platforms("pull_request", needed=False) == []
    assert names(systems.platforms("push")) == systems.NAMES
    assert names(systems.platforms("push", tested=["linux-x86_64", "windows-x86_64"])) == [
        "linux-arm64", "macos-x86_64", "macos-arm64"]
    # macOS Intel is never tested by a pull request, so a push runs it whatever the tested list says.
    assert names(systems.platforms("push", tested=systems.NAMES)) == ["macos-x86_64"]
    assert names(systems.platforms("")) == systems.NAMES


def test_a_failed_lookup_of_the_tested_trees_runs_every_system(monkeypatch, capsys):
    asked = []

    def count(name):
        asked.append(name)
        if name.startswith("tested-linux-arm64"):
            return 1
        if name.startswith("tested-windows"):
            return 0
        raise OSError("the API is down")

    assert systems.tested_platforms("abc", count) == ["linux-arm64"]
    assert not any("macos-x86_64" in name for name in asked)

    def gh_fails(*args, **kwargs):
        raise subprocess.CalledProcessError(1, "gh")

    monkeypatch.setenv("GITHUB_REPOSITORY", "o/r")
    monkeypatch.setattr(systems.subprocess, "run", gh_fails)
    assert systems.main(["tested", "abc"]) == 0
    line = next(line for line in capsys.readouterr().out.splitlines() if line.startswith("tested="))
    assert line == "tested=" and names(systems.platforms("push", tested=line[7:].split())) == systems.NAMES


def test_the_platforms_command_reads_event_needed_and_tested_from_the_environment(monkeypatch, capsys):
    def picked(**env):
        for key in ("EVENT", "NEEDED", "TESTED"):
            monkeypatch.delenv(key, raising=False)
        for key, value in env.items():
            monkeypatch.setenv(key, value)
        assert systems.main(["platforms"]) == 0
        out = capsys.readouterr().out
        matrix = json.loads(next(line for line in out.splitlines() if line.startswith("matrix=")).split("=", 1)[1])
        return names(matrix["include"])

    assert picked(EVENT="pull_request", NEEDED="true") == [n for n in systems.NAMES if n != "macos-x86_64"]
    assert picked(EVENT="pull_request", NEEDED="false") == []
    assert picked(EVENT="push", TESTED="linux-x86_64 linux-arm64 macos-x86_64") == [
        "windows-x86_64", "macos-x86_64", "macos-arm64"]
    assert picked(EVENT="push", TESTED="") == systems.NAMES
    assert picked() == systems.NAMES


def test_the_files_that_need_platforms_run_all_five(capsys):
    for path in ("vm/interp.c", "vm/jit/emit_a64.c", "vm/third_party/libuv", "tests/fixtures/native/peer.c",
                 "examples/ffi/main.agc", "examples/native_module/agentica.toml", "Makefile", "mk/release.mk",
                 ".gitmodules", "bootstrap/stage0.agcb", "VERSION", "tools/release.py", "tools/release-check.sh",
                 ".github/workflows/release.yml", ".github/workflows/platforms.yml", ".github/actions/msys2/action.yml",
                 "tools/ci_systems.py", "tools/conformance.py", "tests/agentica_test.py", "tests/conftest.py",
                 "tests/windows_support.py", "tests/test_windows_process_cleanup.py", "tests/test_process_lifecycle.py",
                 "tests/test_filesystem.py", "tests/test_bdd_posix.py", "tests/vm_os_support.py",
                 "tests/package_support.py", "tests/vm_diff_support.py", "tests/fixtures/bdd_logged_binary.c",
                 "tests/fixtures/cache/compiler_probe.c", ".gitattributes", "tools/ci_changes.py",
                 "compiler/io/native_build.agc", "compiler/packages/native_library.agc",
                 "compiler/packages/native_build.agc", "pyproject.toml", "poetry.lock"):
        assert changes.classify(["compiler/app/cli.agc", path])["platforms"], path
    assert "platforms: needed (vm/interp.c)" in capsys.readouterr().err
    for files in (["compiler/app/cli.agc", "compiler/check/check_call.agc"], ["stdlib/cache.agc"], ["docs/x.md"],
                  ["tests/test_vm_bits.py", "tests/fixtures/vm/hello.agc"], [".github/workflows/ci.yml"]):
        assert not changes.classify(files)["platforms"], files
    assert "platforms: not needed (no file needs them)" in capsys.readouterr().err


def test_a_probe_names_systems_and_shorthands_and_refuses_an_unknown_one():
    assert names(systems.probe("macos")) == ["macos-x86_64", "macos-arm64"]
    assert names(systems.probe("macos-arm64, linux-x86_64")) == ["linux-x86_64", "macos-arm64"]
    assert names(systems.probe("all")) == systems.NAMES
    for bad in ("", " , ", "macos-arm", "darwin"):
        with pytest.raises(ValueError):
            systems.probe(bad)


def test_the_output_lines_are_a_matrix_of_the_whole_rows(capsys):
    assert systems.main(["probe", "windows"]) == 0
    lines = dict(line.split("=", 1) for line in capsys.readouterr().out.splitlines())
    assert json.loads(lines["matrix"]) == {"include": [systems.SYSTEMS[2]]}
    assert (lines["count"], lines["all"]) == ("1", "false")
    assert systems.main(["probe", "nothing"]) == 2


def test_a_probe_takes_only_values_that_cannot_reach_a_shell():
    good = probe.settings({"TESTS": "tests/test_vm_bits.py tests/test_process.py::test_x[a-b]", "K": "a or b",
                           "TARGET": "conformance-area/processes JOBS=2", "PROGRAM": "examples/classify.agc",
                           "REPEAT": "3", "SCHEDULERS": "4"}, full=True)
    assert good["target"] == ["conformance-area/processes", "JOBS=2"] and good["repeat"] == 3
    for env in ({}, {"TESTS": "tests/../x.py"}, {"TESTS": "tests/test_none.py"}, {"TARGET": "vm-test;id"},
                {"TARGET": "X=$(shell id)"}, {"TARGET": "-f/etc/passwd"}, {"PROGRAM": "/etc/x.agc"},
                {"PROGRAM": "../x.agc"}, {"TESTS": "tests/test_vm_bits.py", "REPEAT": "0"},
                {"TESTS": "tests/test_vm_bits.py", "SCHEDULERS": "many"},
                {"TESTS": "tests/test_vm_os_remove.py", "PROBE_ISOLATED": "tests/test_vm_os_remove.py"}):
        with pytest.raises(probe.Usage):
            probe.settings(env, full=True)


TREE = {
    "compiler/app/main.agc": 'import Front from "std/front"\n',
    "stdlib/front.agc": 'import Dep from "std/dep"\n',
    "stdlib/dep.agc": "",
    "stdlib/prelude/list.agc": "",
    "stdlib/port.agc": "",
    "stdlib/user.agc": 'import Port from "std/port"\n',
    "stdlib/lone.agc": "",
    "tests/std/port_test.agc": 'import Port from "std/port"\n',
    "tests/test_std_port.py": 'DRIVER = FIXTURES / "port" / "driver.agc"\n',
    "tests/test_spec_user.py": 'SOURCE = "import User from \\"std/user\\""\n',
    "tests/test_frontend_modules.py": "",
    "tests/fixtures/port/driver.agc": 'import Port from "std/port"\n',
    "tests/fixtures/vm/uses-port.agc": 'import Port from "std/port"\n',
    "tests/fixtures/vm/uses-port.expected": "std/port\n",
    "tests/fixtures/frontend/modules/port/root.agc": 'import Port from "std/port"\n',
    "tests/fixtures/frontend/frozen/corpus/stdlib.json": '{"std/lone": ""}\n',
    "tests/fixtures/orphan.agc": 'import Lone from "std/lone"\n',
}


@pytest.fixture
def tree(tmp_path):
    for name, text in TREE.items():
        (tmp_path / name).parent.mkdir(parents=True, exist_ok=True)
        (tmp_path / name).write_text(text, encoding="utf-8")
    subprocess.run(["git", "init", "-q", str(tmp_path)], check=True)
    subprocess.run(["git", "-C", str(tmp_path), "add", "."], check=True)
    (tmp_path / "tests" / "__pycache__").mkdir()
    (tmp_path / "tests" / "__pycache__" / "test_x.pyc").write_text('"std/port"', encoding="utf-8")
    return tmp_path


def test_a_portable_std_module_with_its_tests_and_docs_takes_the_light_path(tree):
    out = changes.classify(["stdlib/port.agc", "tests/std/port_test.agc", "tests/fixtures/port/driver.agc",
                            "CHANGELOG.md", "site/content/library/port.md", ".agents/skills/x/SKILL.md", ""], tree)
    assert out["std_only"] and not (out["c"] or out["cchecker"] or out["trace"])
    tests = out["std_tests"].split()
    assert set(tests) == set(changes.ALWAYS) | {"tests/test_spec_user.py", "tests/test_std_port.py"}
    assert tests == sorted(tests) and out["std_fixtures"] == "uses-port"


def test_a_spanish_page_is_docs_and_takes_the_light_path_too(tree):
    out = changes.classify(["stdlib/port.agc", "tests/std/port_test.agc", "tests/fixtures/port/driver.agc",
                            "site/content.es/_index.md"], tree)
    assert out["std_only"] and "tests/test_std_port.py" in out["std_tests"].split()


def test_a_change_to_the_programming_skill_adds_the_skill_catalog(tree):
    skill = ".agents/skills/agentica-programming/references/port.md"
    assert "tests/test_skill_catalog.py" in changes.classify(["stdlib/port.agc", skill], tree)["std_tests"].split()
    assert "tests/test_skill_catalog.py" not in changes.classify(["stdlib/port.agc"], tree)["std_tests"].split()


def test_the_front_end_std_modules_and_any_other_file_take_the_full_path(tree, capsys):
    for files in (["stdlib/dep.agc"], ["stdlib/front.agc"], ["stdlib/prelude/list.agc"], ["stdlib/MODULES"],
                  ["stdlib/port.agc", "compiler/app/main.agc"], ["stdlib/port.agc", "tests/test_vm_bits.py"],
                  ["tests/std/front_test.agc"], ["docs/x.md"], ["stdlib/lone.agc"],
                  ["stdlib/port.agc", "tests/README.md"], ["stdlib/port.agc", "site/layouts/page.html"]):
        out = changes.classify(files, tree)
        assert not out["std_only"] and out["std_tests"] == out["std_fixtures"] == "", files
    assert "tests/fixtures/orphan.agc uses std/lone" in capsys.readouterr().err


def test_the_c_trace_and_cchecker_outputs_and_a_run_of_everything(capsys):
    def picked(files):
        out = changes.classify(files)
        return [key for key in ("c", "trace", "cchecker", "shared") if out[key]]

    assert picked(["vm/trace.c"]) == ["c", "trace", "cchecker", "shared"]
    assert picked(["tests/fixtures/native/peer.c", "examples/ffi/lib.c"]) == ["c", "shared"]
    assert picked(["tests/fixtures/vm/hello.agc", "tests/fixtures/vm/hello.expected"]) == ["shared"]
    assert picked(["tests/test_vm_channel.py"]) == ["shared"]
    assert picked(["tests/vm_os_support.py"]) == ["shared"]
    assert picked(["tests/fixtures/frontend/catalog/x", "tests/test_spec_type_at.py"]) == ["shared"]
    assert picked(["tests/fixtures/cli/forms.json", "tests/test_spec_checker.py", "tests/test_frontend_lexer.py",
                   "tests/test_cli_forms.py", "tests/fixtures/frontend/frozen/a.json", "tests/std/x_test.agc",
                   "tests/bdd/specs/a.feature", "compiler/lexer/lexer.agc", "stdlib/port.agc"]) == []
    assert picked(["cchecker-baseline.json"]) == ["cchecker"]
    assert picked(["compiler/app/cli.agc", "examples/ffi/main.agc"]) == []
    changes.main(["ci_changes.py", "--all"])
    assert capsys.readouterr().out.splitlines() == ["c=true", "trace=true", "cchecker=true", "shared=true",
                                                    "platforms=true",
                                                    "std_only=false", "std_tests=", "std_fixtures="]


TESTS_IMPORT = re.compile(r"^[ \t]*(?:from tests((?:\.\w+)*) import (\([^)]*\)|[^\n]*)|import tests((?:\.\w+)+))", re.M)
# What only the front-end, CLI, std and BDD tests read: a path in a string, or a folder of FIXTURES.
EXCLUDED_READ = re.compile(r"fixtures/frontend/(?!catalog)|fixtures/cli\b|tests/std\b|tests/bdd\b"
                           r"|FIXTURES\s*/\s*[\"'](cli\b|frontend(?!/catalog))")


def without_docstrings(text):
    """The source of a module with no comments and no docstrings, so that a path in a sentence is not a read."""
    tree = ast.parse(text)
    for node in ast.walk(tree):
        body = getattr(node, "body", None)
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)) and body:
            if isinstance(body[0], ast.Expr) and isinstance(getattr(body[0], "value", None), ast.Constant):
                body[0].value = ast.Constant(value="")
    return ast.unparse(tree)


def imported_tests_files(text):
    """The tests/ files that `from tests.a.b import c`, `from tests import (a, b)` and `import tests.a.b` name."""
    found = []
    for dotted, names, plain in TESTS_IMPORT.findall(text):
        base = (dotted or plain).replace(".", "/").strip("/")
        listed = [] if plain else [n.split(" as ")[0].strip() for n in re.sub(r"#[^\n]*|[()]", "", names).split(",")]
        for name in [""] + listed:
            path = "/".join(part for part in ("tests", base, name) if part)
            found += [f"{path}.py", f"{path}/__init__.py"]
    return [path for path in found if (ROOT / path).is_file()]


def test_no_module_that_make_test_shared_runs_or_helper_it_imports_is_excluded_from_the_shared_output():
    listed = re.search(r"^VM_PY_TESTS = (.*)$", (ROOT / "mk" / "vm-test.mk").read_text(encoding="utf-8"), re.M).group(1)
    todo = [word for word in listed.split() if word.startswith("tests/")] + ["tests/conftest.py"]
    todo += [f"tests/{path.name}" for path in (ROOT / "tests").glob("test_vm_diff_*.py")]
    assert len(todo) > 20
    seen, reads = set(), []
    while todo:
        module = todo.pop()
        if module in seen:
            continue
        seen.add(module)
        text = (ROOT / module).read_text(encoding="utf-8")
        todo += imported_tests_files(text)
        code = re.sub(r"[\"']\s*/\s*[\"']", "/", without_docstrings(text))
        reads += [f"{module}: {found.group(0)}" for found in EXCLUDED_READ.finditer(code)]
    assert "tests/vm_os_support.py" in seen and "tests/test_spec_type_at.py" in seen
    assert [path for path in sorted(seen) if changes.SHARED_EXCLUDED.match(path)] == []
    assert reads == []


def test_imported_tests_files_follow_dotted_and_parenthesised_imports():
    assert imported_tests_files("from tests import (agentica_test,\n    vm_os_support as vos)\nimport tests.span_support\n"
                                "from tests.agentica_test import run\n") == [
        "tests/agentica_test.py", "tests/vm_os_support.py", "tests/span_support.py", "tests/agentica_test.py"]


SLOW_EVIDENCE = re.compile(r"@slow|agentica_slow|mark\.slow|@given|\bSLOW\b")


def test_no_test_module_outside_the_slow_tier_pattern_has_a_slow_case():
    pattern = re.search(r"^SLOW_MODULE_PATTERN = (.*)$", (ROOT / "mk" / "test.mk").read_text(encoding="utf-8"), re.M)
    selected = re.compile(pattern.group(1))
    modules = {path: path.read_text(encoding="utf-8") for path in sorted((ROOT / "tests").glob("*.py"))}
    helpers = [path.stem for path, text in modules.items()
               if not path.name.startswith("test_") and path.stem not in ("agentica_test", "conftest")
               and SLOW_EVIDENCE.search(text)]
    for path, text in modules.items():
        if path.name.startswith("test_") and not selected.search(text):
            assert not SLOW_EVIDENCE.search(text), path.name
            assert not [h for h in helpers if re.search(rf"\b{h}\b", text)], path.name


def test_the_std_modules_that_the_front_end_imports_are_not_portable():
    modules = changes.std_modules(changes.ROOT)
    front = changes.front_end_std(changes.ROOT, modules)
    assert {"toml", "regex", "http", "uri", "binary", "archive", "bdd", "bdd/tags", "test/runner", "test/report",
            "analysis", "prelude/list"} <= front
    assert {"logger", "actor", "eag", "html"} <= front
    assert {"cache", "cookie", "option_parser", "supervisor"}.isdisjoint(front)


STEP_WATCH = [sys.executable, str(ROOT / "tools" / "step_watch.py")]
PROC = pytest.mark.skipif(not Path("/proc").is_dir(), reason="the dump reads /proc")
POSIX = pytest.mark.skipif(os.name != "posix", reason="signals")


def watch_env(path=None, sudo="0"):
    env = {**os.environ, "STEP_WATCH_SUDO": sudo}
    if path:
        env["PATH"] = f"{path}{os.pathsep}{env['PATH']}"
    return env


def watch(*words, after=1, path=None):
    return subprocess.run([*STEP_WATCH, "--after", str(after), "--", *words], capture_output=True, text=True,
                          timeout=60, env=watch_env(path))


@contextlib.contextmanager
def watching(tmp_path, *words, after=1, path=None, sudo="0", **popen):
    """The wrapper around a long command, running; its standard error goes to a file that the test polls."""
    log = tmp_path / "stderr.txt"
    with log.open("w", encoding="utf-8") as err:
        wrapper = subprocess.Popen([*STEP_WATCH, "--after", str(after), "--", *words], stdout=subprocess.PIPE,
                                   stderr=err, text=True, env=watch_env(path, sudo), **popen)
        try:
            yield wrapper, log
        finally:
            if wrapper.poll() is None:
                wrapper.kill()
            wrapper.wait()
            wrapper.stdout.close()


def wait_for(log, marker, seconds=30):
    deadline = time.monotonic() + seconds
    while marker not in log.read_text(encoding="utf-8"):
        assert time.monotonic() < deadline, log.read_text(encoding="utf-8")
        time.sleep(0.05)
    return log.read_text(encoding="utf-8")


def is_gone(pid, seconds=10):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        try:
            state = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8").rsplit(")", 1)[1].split()[0]
        except OSError:
            return True
        if state == "Z":
            return True
        time.sleep(0.05)
    return False


def fake_tool(directory, name, body):
    path = directory / name
    path.write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8")
    path.chmod(0o755)


@PROC
@POSIX
def test_step_watch_dumps_the_threads_and_the_children_of_a_slow_command(tmp_path):
    with watching(tmp_path, "sh", "-c", "echo out; sleep 30 & wait", start_new_session=True) as (wrapper, log):
        dump = wait_for(log, "end of the dump")
        os.killpg(wrapper.pid, signal.SIGTERM)
        assert wrapper.wait(timeout=20) == 143
        assert wrapper.stdout.read() == "out\n"
    assert "still running after 1 s" in dump and "WCHAN" in dump
    assert re.search(r"^\s*\d+\s+\d+\s+\S+\s+\S+\s+\S+\s+sleep 30$", dump, re.M)
    assert re.search(r"pid \d+ tid \d+ wchan: \S+ syscall: ", dump)


def test_step_watch_is_silent_for_a_fast_command_and_passes_the_exit_code_through():
    result = watch(sys.executable, "-c", "import sys; print('out'); sys.exit(3)", after=30)
    assert (result.returncode, result.stdout, result.stderr) == (3, "out\n", "")
    assert watch("step-watch-no-such-command").returncode == 127


@PROC
@POSIX
def test_step_watch_ends_with_the_command_when_ps_is_stuck(tmp_path):
    fake_tool(tmp_path, "ps", f'touch "{tmp_path}/ps.called"\nexec sleep 30')
    started = time.monotonic()
    result = watch(sys.executable, "-c", "import time; time.sleep(2)", path=tmp_path)
    assert result.returncode == 0
    assert time.monotonic() - started < 8
    assert (tmp_path / "ps.called").exists()


@POSIX
def test_step_watch_ends_a_command_and_its_children_when_the_runner_signals_the_group(tmp_path):
    # Simulates the runner, which signals the process group of the step: the wrapper leads its own session here.
    with watching(tmp_path, "sh", "-c", "sleep 30 & echo $!; wait", after=300, start_new_session=True) as (wrapper, _):
        grandchild = int(wrapper.stdout.readline())
        os.killpg(wrapper.pid, signal.SIGTERM)
        assert wrapper.wait(timeout=20) == 143
        assert is_gone(grandchild)


@POSIX
def test_step_watch_forwards_a_signal_sent_to_the_wrapper_alone(tmp_path):
    with watching(tmp_path, "sh", "-c", "echo $$; exec sleep 30", after=300) as (wrapper, _):
        command = int(wrapper.stdout.readline())
        wrapper.send_signal(signal.SIGINT)
        assert wrapper.wait(timeout=20) == 130
        assert is_gone(command)


@PROC
@POSIX
@pytest.mark.skipif(os.geteuid() == 0, reason="root reads the kernel stacks itself, so sudo is never asked")
def test_step_watch_reads_the_kernel_stacks_through_sudo(tmp_path):
    fake_tool(tmp_path, "sudo", 'echo "fake-sudo-stack $*"')
    with watching(tmp_path, "sleep", "30", path=tmp_path, sudo="1") as (wrapper, log):
        dump = wait_for(log, "end of the dump")
    assert re.search(r"kernel stacks:\nfake-sudo-stack -n tail -n \+1 /proc/\d+/task/\d+/stack", dump)


@PROC
@POSIX
def test_step_watch_kills_the_command_when_the_wrapper_is_killed(tmp_path):
    with watching(tmp_path, "sh", "-c", "echo $$; exec sleep 30", after=300, start_new_session=True) as (wrapper, _):
        command = int(wrapper.stdout.readline())
        wrapper.kill()
        assert wrapper.wait(timeout=20) == -signal.SIGKILL
        assert is_gone(command)
