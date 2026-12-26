"""`agentica build --exe`: one file that runs like `agentica run` (docs/vm/08-loader-and-cli.md, "The carried program").

A built file is as large as the binary, so one build serves many cases. The refusals write no file. What a damaged file
says is in tests/test_vm_carried.py.
"""
import contextlib
import json
import os
import shutil
import subprocess

import pytest

from tests.agentica_test import (FIXTURES, TARGET_OS, WINDOWS, agentica_version, binary, cli, front_end_command,
                                 known_issue, run, vm_environment, write_tree)
from tests.test_vm_native import NATIVE_CALLS

SUFFIX = ".exe" if WINDOWS else ""
HERE = "windows" if WINDOWS else "linux"
LIBM = "ucrtbase.dll" if WINDOWS else "libm.so.6"
OPTIONS = ["--deny-run", "--seed", "77", "--schedulers", "4", "--max-heap", "512M"]

TLS = (FIXTURES / "vm" / "tls-echo.agc").read_text(encoding="utf-8").replace("def main()", "def echo(dir: String)") \
    .replace("  dir = System.args()[0]\n", "")
MAIN = '''import Far from "pkg/far/crash"
import Tls from "lib/tls"

def main() -> Void
  args = System.args()
  case args[0]
    "tls" -> Tls.echo(args[1])
    "crash" -> puts(Far.divide(args.length - 1))
    "limits" ->
      puts(Random.seed)
      puts(Process.spawn_captured("x", [], Process.Options(timeout_ms: 5000)).message)
    _ ->
      puts("args #{args}")
      puts("line #{IO.gets()}")
      IO.warn("to stderr")
      System.exit(3)
  end
end
'''
FILES = {"agentica.toml": 'name = "app"\n', "lib/tls.agc": TLS, "main.agc": MAIN}
LIBRARY = {"far/crash.agc": "def divide(by: Int) -> Int = 1 / by\n"}
OK = 'def main() -> Void\n  puts("ok")\nend\n'

built_file = known_issue(TARGET_OS == "darwin", 2436, "a changed copy of the binary needs a new signature")


def agentica(folder, *words, **extra):
    return run([*cli(), *words], cwd=folder, env=vm_environment({"AGENTICA_BUILD_DIR": None, **extra}))


def remove(path):
    # Windows may hold a file that just ran for a moment; the temporary root is swept later.
    with contextlib.suppress(PermissionError):
        path.unlink()


def project(folder):
    """The project of FILES in `folder`, whose library is outside it, and the environment that finds the library."""
    write_tree(folder / "project", FILES)
    write_tree(folder / "machine" / "libraries", LIBRARY)
    cache = "LOCALAPPDATA" if WINDOWS else "XDG_CACHE_HOME"
    return {"AGENTICA_PATH": folder / "machine" / "libraries", cache: folder / "machine" / "cache"}


@pytest.fixture(scope="module")
def built(tmp_path_factory):
    """The file, moved alone to another folder under another name, and the project it was built from."""
    folder = tmp_path_factory.mktemp("build ñ")
    extra = project(folder)
    done = agentica(folder / "project", *OPTIONS, "build", "--exe", "main.agc", **extra)
    made = folder / "project" / ("main" + SUFFIX)
    size = made.stat().st_size
    assert (done.code, done.stdout, done.stderr) == (0, "built main%s (%.1f MB)\n" % (SUFFIX, size / 1e6), "")
    assert os.name != "posix" or made.stat().st_mode & 0o7777 == 0o755
    moved = tmp_path_factory.mktemp("away") / ("other name" + SUFFIX)
    shutil.move(made, moved)
    yield moved, folder / "project", extra
    remove(moved)


@built_file
@pytest.mark.parametrize("words", [
    ["echo", "two words", "", "ñandú"], ["--version"], ["--help"], ["limits"], ["tls", FIXTURES / "tls"]])
def test_a_built_file_runs_as_agentica_run_with_its_fixed_options(built, tmp_path, words):
    app, folder, extra = built
    environment = vm_environment({"PATH": ""})
    got = run([app, *words], stdin="typed\n", cwd=tmp_path, env=environment)
    peer = run([*cli(), *OPTIONS, "main.agc", *words], stdin="typed\n", cwd=folder, env=vm_environment(extra))
    assert got == peer
    assert got.code == (0 if words[0] in ("limits", "tls") else 3)
    if words[0] == "limits":
        assert got.stdout.startswith("77\n") and "denied: --deny-run" in got.stdout


@built_file
def test_a_runtime_error_names_the_sources_and_no_folder_of_the_builder(built, tmp_path):
    got = run([built[0], "crash"], cwd=tmp_path, env=vm_environment())
    assert (got.code, got.stdout) == (1, "")
    assert "pkg/far/crash.agc:1:" in got.stderr and "main.agc:8:" in got.stderr


@built_file
def test_another_folder_and_cache_give_the_same_bytes_without_their_paths(built, tmp_path):
    extra = project(tmp_path / "deeper" / "folder")
    out = tmp_path / ("again" + SUFFIX)
    out.write_text("old")
    source = "deeper/folder/project/main.agc"
    done = agentica(tmp_path, *OPTIONS, "build", "--exe", source, "-o", "again", "--json", **extra)
    answer = json.loads(done.stdout)
    data = out.read_bytes()
    out.unlink()
    assert answer == {"ok": True, "file": out.name, "size": len(data), "agentica": agentica_version(),
                      "system_libraries": []}
    assert data == built[0].read_bytes()
    program = data[binary().stat().st_size:]
    assert len(program) > 1000
    for path in (built[1].parent, tmp_path, "libraries"):
        assert str(path).encode() not in program and str(path).replace("\\", "/").encode() not in program


@built_file
@NATIVE_CALLS
def test_a_library_of_the_system_and_the_own_path_are_warnings(tmp_path):
    write_tree(tmp_path, {"main.agc": (
        'extern "%s"\n  def cos(x: C.Double) -> C.Double\nend\n\ndef main() -> Void\n  puts(cos(0.0))\n'
        '  puts(Native.load("agentica-no-such-library").ok?)\n  puts(System.executable())\nend\n' % LIBM)})
    done = agentica(tmp_path, "--json", "build", "--exe", "./main.agc", "-o", "app" + SUFFIX)
    app = tmp_path / ("app" + SUFFIX)
    got = run([app], env=vm_environment())
    remove(app)
    warnings = [json.loads(line) for line in done.stderr.splitlines()]
    assert [(w["code"], w["warning"], w["file"], w["range"]["start"]["line"]) for w in warnings] == [
        ("BUILD-SYSTEM-LIBRARY", True, "./main.agc", 2), ("BUILD-SYSTEM-LIBRARY", True, "./main.agc", 7),
        ("BUILD-SELF", True, "./main.agc", 8)]
    assert json.loads(done.stdout)["system_libraries"] == [LIBM, "agentica-no-such-library"]
    lines = got.stdout.splitlines()
    assert (got.code, lines[:2], os.path.samefile(tmp_path, os.path.dirname(lines[2]))) == (0, ["1.0", "false"], True)


EXTERN = 'extern "demo"\n  def cos(x: C.Double) -> C.Double\nend\n\ndef main() -> Void\n  puts(cos(0.0))\nend\n'
MODULE = 'name = "app"\n\n[native.demo]\n'
REFUSED = {
    "std/code": ([], {"main.agc": 'import Code from "std/code"\n\n' + OK.replace('"ok"', 'Code.check("").ok?')},
                 "BUILD-CODE"),
    "std/bdd": ([], {"main.agc": 'import BDD from "std/bdd"\n\ndef main() -> Void\n  BDD.run([])\nend\n'},
                "BUILD-CODE"),
    "file": ([], {"main.agc": EXTERN, "native/demo.bin": "x",
                  "agentica.toml": MODULE + '%s = { file = "native/demo.bin" }\n' % HERE}, "BUILD-NATIVE"),
    "optional build": ([], {"main.agc": EXTERN, "native/demo.c": "",
                            "agentica.toml": MODULE + 'build = { sources = ["native/demo.c"] }\noptional = true\n'},
                       "BUILD-NATIVE"),
    "denied extern": (["--deny-net"], {"main.agc": EXTERN}, "BUILD-NATIVE-DENIED"),
    "denied builtin": (["--sandbox"], {"main.agc": OK.replace('"ok"', "Native.null?(Native.null())")},
                       "BUILD-NATIVE-DENIED"),
}


@built_file
@pytest.mark.parametrize("name", REFUSED)
def test_a_program_that_could_not_run_alone_is_refused(tmp_path, name):
    options, files, code = REFUSED[name]
    write_tree(tmp_path, files)
    before = sorted(tmp_path.rglob("*"))
    done = agentica(tmp_path, *options, "--json", "build", "--exe", "main.agc")
    assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (1, "", code)
    assert sorted(tmp_path.rglob("*")) == before


@pytest.mark.parametrize("words", [
    ["build", "main.agc"], ["build", "--exe"], ["build", "--exe", "main.agc", "lib.agc"],
    ["build", "--exe", "main.agc", "-o"], ["build", "--exe", "--seed", "1", "main.agc"],
    ["--coverage", "x", "build", "--exe", "main.agc"], ["--dump", "build", "--exe", "main.agc"]])
def test_a_mistake_in_the_words_is_a_usage_error(tmp_path, words):
    write_tree(tmp_path, {"main.agc": OK})
    done = agentica(tmp_path, "--json", *words)
    assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (2, "", "QUERY-USAGE")
    for bad in (["--flush-timeout", "86400001"], ["--max-heap", "1025G"]):
        assert agentica(tmp_path, *bad, "build", "--exe", "main.agc").code == 2
    assert os.listdir(tmp_path) == ["main.agc"]


def test_macos_is_refused_before_the_program_is_read(tmp_path):
    done = agentica(tmp_path, "--json", "build", "--exe", "missing.agc")
    code = "BUILD-SYSTEM" if TARGET_OS == "darwin" else "QUERY-USAGE"
    assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (2, "", code)


@built_file
def test_an_output_that_cannot_be_written_leaves_everything_as_it_was(tmp_path):
    write_tree(tmp_path, {"main.agc": 'import Lib from "lib"\n\n' + OK.replace('"ok"', "Lib.one()"),
                          "lib.agc": "def one() -> Int = 1\n", "folder/old": "old"})
    before = sorted(tmp_path.rglob("*"))
    outputs = ["folder/", "missing/app", binary()]
    if os.name == "posix":
        outputs += ["folder", "main.agc", "lib.agc", "/dev/null"]
    for output in outputs:
        done = agentica(tmp_path, "--json", "build", "--exe", "main.agc", "-o", output)
        assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (2, "", "BUILD-OUTPUT"), output
    if os.name == "posix":
        script = 'trap "" XFSZ; ulimit -f 4096; exec "$0" --json build --exe main.agc -o folder/old'
        full = subprocess.run(["sh", "-c", script, *cli()], cwd=tmp_path, env=vm_environment(), capture_output=True)
        assert (full.returncode, json.loads(full.stderr)["code"]) == (2, "BUILD-OUTPUT")
    assert sorted(tmp_path.rglob("*")) == before
    assert (tmp_path / "folder" / "old").read_text() == "old"


@built_file
def test_only_a_binary_with_one_empty_slot_is_a_base(built, tmp_path):
    write_tree(tmp_path, {"main.agc": OK, "text": "no slot"})
    for base in (built[0], tmp_path / "text"):
        done = run(front_end_command(base, "--json", "build", "--exe", "main.agc"), cwd=tmp_path, env=vm_environment())
        assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (2, "", "BUILD-BASE")
    assert sorted(os.listdir(tmp_path)) == ["main.agc", "text"]
