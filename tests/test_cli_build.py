"""`agentica build --exe`: one file that runs like `agentica run` (docs/vm/08-loader-and-cli.md, "The carried program").

A built file is as large as the binary, so one build serves many cases. The refusals write no file. What a damaged file
says is in tests/test_vm_carried.py.
"""
import contextlib
import json
import os
import platform
import re
import shutil
import subprocess

import pytest

from tests.agentica_test import (FIXTURES, ROOT, SKIP_HOST_ONLY, TARGET_OS, WINDOWS, agentica_version, binary, cli,
                                 front_end_command, host_only, run, skip, tool, vm_environment, write_tree)
from tests.test_cli_aot import HEAD, MAIN as MARKED_MAIN, OUTPUT, Project, codes, notices
from tests.test_vm_carried import HEAD as IMAGE_HEAD, MAGIC, SLOT
from tests.test_vm_native import LIBM, NATIVE_CALLS
from tests.windows_support import application_manifest

SUFFIX = ".exe" if WINDOWS else ""
MACOS = TARGET_OS == "darwin"
HERE = "windows" if WINDOWS else "macos" if MACOS else "linux"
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


def agentica(folder, *words, **extra):
    return run([*cli(), *words], cwd=folder, env=vm_environment({"AGENTICA_BUILD_DIR": None, **extra}))


def program_of(data):
    """The options and the bytecode that a built file carries."""
    offset, length, _, _ = SLOT.unpack_from(data, data.index(MAGIC) + len(MAGIC))
    return data[offset:offset + length]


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


def test_a_runtime_error_names_the_sources_and_no_folder_of_the_builder(built, tmp_path):
    got = run([built[0], "crash"], cwd=tmp_path, env=vm_environment())
    assert (got.code, got.stdout) == (1, "")
    assert "pkg/far/crash.agc:1:" in got.stderr and "main.agc:8:" in got.stderr


def test_another_folder_and_cache_give_the_same_bytes_without_their_paths(built, tmp_path):
    extra = project(tmp_path / "deeper" / "folder")
    # The name is the same: the signature of macOS holds it.
    out = tmp_path / "again" / ("main" + SUFFIX)
    write_tree(tmp_path, {"again/main" + SUFFIX: "old"})
    source = "deeper/folder/project/main.agc"
    done = agentica(tmp_path, *OPTIONS, "build", "--exe", source, "-o", "again/main", "--json", **extra)
    answer = json.loads(done.stdout)
    data = out.read_bytes()
    out.unlink()
    assert answer == {"ok": True, "file": "again/" + out.name, "size": len(data), "agentica": agentica_version(),
                      "system_libraries": []}
    assert data == built[0].read_bytes()
    program = program_of(data)
    assert len(program) > 1000
    for path in (built[1].parent, tmp_path, "libraries"):
        assert str(path).encode() not in program and str(path).replace("\\", "/").encode() not in program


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


# The certificate is in no certificate store, so nobody trusts the signature. Set-AuthenticodeSignature wants a key that
# a PFX brought, not the one of the new certificate: Windows keeps that key in a file of the profile until Dispose.
SIGN = """
$ErrorActionPreference = 'Stop'
$x509 = 'Security.Cryptography.X509Certificates.'
$request = New-Object ($x509 + 'CertificateRequest') 'CN=Agentica test', ([Security.Cryptography.RSA]::Create(2048)),
  ([Security.Cryptography.HashAlgorithmName]::SHA256), ([Security.Cryptography.RSASignaturePadding]::Pkcs1)
$usages = New-Object Security.Cryptography.OidCollection
[void]$usages.Add((New-Object Security.Cryptography.Oid '1.3.6.1.5.5.7.3.3'))
$request.CertificateExtensions.Add((New-Object ($x509 + 'X509EnhancedKeyUsageExtension') $usages, $false))
$now = [DateTimeOffset]::Now
$made = $request.CreateSelfSigned($now.AddDays(-1), $now.AddDays(1))
$certificate = New-Object ($x509 + 'X509Certificate2') ($made.Export('Pfx', 'x')), 'x'
[void](Set-AuthenticodeSignature -LiteralPath $env:SIGNED -Certificate $certificate -HashAlgorithm SHA256)
$certificate.Dispose()
"""
STATUS = "(Get-AuthenticodeSignature -LiteralPath $env:SIGNED).Status.ToString()"


def powershell(script, signed):
    # Without PSModulePath (os.environ has its names in upper case), Windows PowerShell does not find the modules of a
    # newer PowerShell in place of its own.
    done = run([tool("powershell.exe"), "-NoProfile", "-NonInteractive", "-Command", script],
               env=vm_environment({"SIGNED": signed, "PSMODULEPATH": None}))
    assert done.code == 0, done
    return done.stdout.strip()


@host_only(os.name != "nt", "reads the resources of a file with the Windows loader")
def test_a_built_file_keeps_the_application_manifest(built):
    assert application_manifest(built[0]) == application_manifest(binary())


@host_only(not WINDOWS, "only Windows has signatures in its executable files")
def test_a_signed_file_runs_and_its_signature_covers_the_program(built, tmp_path):
    plain, signed = built[0].read_bytes(), tmp_path / "signed.exe"
    signed.write_bytes(plain)
    assert powershell(STATUS, signed) == "NotSigned"
    powershell(SIGN, signed)
    data, start = signed.read_bytes(), binary().stat().st_size
    assert len(data) > len(plain) and data[start:len(plain)] == plain[start:], "the signature moved the program"
    words = ["echo", "two words"]
    got = run([signed, *words], stdin="typed\n", env=vm_environment())
    assert got == run([built[0], *words], stdin="typed\n", env=vm_environment()) and got.code == 3
    # UnknownError: the bytes are the signed ones, and nobody trusts the certificate.
    assert powershell(STATUS, signed) == "UnknownError"
    remove(signed)
    changed = tmp_path / "changed.exe"
    middle = (start + len(plain)) // 2
    changed.write_bytes(data[:middle] + bytes([data[middle] ^ 1]) + data[middle + 1:])
    status = powershell(STATUS, changed)
    remove(changed)
    assert status == "HashMismatch", "the signature does not cover the program"


@host_only(not MACOS, "codesign is a program of macOS")
def test_codesign_accepts_a_built_file_and_can_sign_it_again(built, tmp_path):
    """That the file starts is no proof of its signature: macOS without System Integrity Protection starts a wrong one."""
    signed, words = tmp_path / "main", ["echo", "two words"]
    shutil.copy(built[0], signed)
    expected = run([built[0], *words], stdin="typed\n", env=vm_environment())
    assert expected.code == 3
    for command in (["--verify", "--strict"], ["--force", "--sign", "-"], ["--verify", "--strict"]):
        done = run(["codesign", *command, "--verbose=4", signed])
        assert done.code == 0, done
    assert run([signed, *words], stdin="typed\n", env=vm_environment()) == expected


EXTERN = 'extern "demo"\n  def cos(x: C.Double) -> C.Double\nend\n\ndef main() -> Void\n  puts(cos(0.0))\nend\n'
MODULE = 'name = "app"\n\n[native.demo]\n'
REFUSED = {
    "std/code": ([], {"main.agc": 'import Code from "std/code"\n\n' + OK.replace('"ok"', 'Code.check("").ok?')},
                 "BUILD-CODE"),
    "std/bdd": ([], {"main.agc": 'import BDD from "std/bdd"\n\ndef main() -> Void\n  BDD.run([])\nend\n'},
                "BUILD-CODE"),
    "file": ([], {"main.agc": EXTERN, "native/demo.bin": "x",
                  "agentica.toml": MODULE + '%s = { file = "native/demo.bin" }\n' % HERE}, "BUILD-NATIVE"),
    "build": ([], {"main.agc": EXTERN, "native/demo.c": "",
                   "agentica.toml": MODULE + 'build = { sources = ["native/demo.c"] }\n'}, "BUILD-NATIVE"),
    "host module": ([], {"main.agc": 'host module Serial\n  def read() -> Int\nend\n\n'
                                     + OK.replace('"ok"', "Serial.read()")}, "BUILD-HOST"),
    "denied extern": (["--deny-net"], {"main.agc": EXTERN}, "BUILD-NATIVE-DENIED"),
    "denied builtin": (["--sandbox"], {"main.agc": OK.replace('"ok"', "Native.null?(Native.null())")},
                       "BUILD-NATIVE-DENIED"),
}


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
    ["build", "--exe", "main.agc", "-o"], ["build", "--exe", "main.agc", "-o", "--json"], ["build", "--exe", "--seed", "1", "main.agc"],
    ["--coverage", "x", "build", "--exe", "main.agc"], ["--dump", "build", "--exe", "main.agc"],
    ["build", "--no-source", "main.agc"],
    ["--native-build", "build", "--exe", "main.agc"], ["--native-prebuilt-only=x", "build", "--exe", "main.agc"]])
def test_a_mistake_in_the_words_is_a_usage_error(tmp_path, words):
    write_tree(tmp_path, {"main.agc": OK})
    done = agentica(tmp_path, "--json", *words)
    assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (2, "", "QUERY-USAGE")
    for bad in (["--flush-timeout", "86400001"], ["--max-heap", "1025G"]):
        assert agentica(tmp_path, *bad, "build", "--exe", "main.agc").code == 2
    assert os.listdir(tmp_path) == ["main.agc"]


def test_an_output_that_cannot_be_written_leaves_everything_as_it_was(tmp_path):
    write_tree(tmp_path, {"main.agc": 'import Lib from "lib"\n\n' + OK.replace('"ok"', "Lib.one()"),
                          "lib.agc": "def one() -> Int = 1\n", "folder/old": "old",
                          "agentica.toml": 'name = "app"\n', "agentica.lock": "version = 1\n"})
    before = sorted(tmp_path.rglob("*"))
    outputs = ["folder/", "missing/app", binary()]
    if os.name == "posix":
        outputs += ["folder", "missing/", "main.agc", "lib.agc", "agentica.toml", "agentica.lock", "/dev/null"]
        if (tmp_path / "MAIN.AGC").exists():
            outputs.append("MAIN.AGC")
    for output in outputs:
        done = agentica(tmp_path, "--json", "build", "--exe", "main.agc", "-o", output)
        assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (2, "", "BUILD-OUTPUT"), output
    done = agentica(tmp_path, "build", "--exe", "main.agc", "-o", "folder/", "--ai")
    assert (done.code, done.stdout) == (2, "") and "BUILD-OUTPUT" in done.stderr
    if os.name == "posix":
        script = 'trap "" XFSZ; ulimit -f 4096; exec "$0" --json build --exe main.agc -o folder/old'
        full = subprocess.run(["sh", "-c", script, *cli()], cwd=tmp_path, env=vm_environment(), capture_output=True)
        assert (full.returncode, json.loads(full.stderr)["code"]) == (2, "BUILD-OUTPUT")
    assert sorted(tmp_path.rglob("*")) == before
    assert (tmp_path / "folder" / "old").read_text() == "old"


def test_only_a_binary_with_one_empty_slot_is_a_base(built, tmp_path):
    write_tree(tmp_path, {"main.agc": OK, "text": "no slot"})
    for base in (built[0], tmp_path / "text"):
        done = run(front_end_command(base, "--json", "build", "--exe", "main.agc"), cwd=tmp_path, env=vm_environment())
        assert (done.code, done.stdout, json.loads(done.stderr)["code"]) == (2, "", "BUILD-BASE")
    assert sorted(os.listdir(tmp_path)) == ["main.agc", "text"]


def test_a_base_that_changes_during_the_build_is_refused(tmp_path):
    write_tree(tmp_path, {"main.agc": OK})
    base = tmp_path / "base"
    shutil.copy(binary(), base)
    command = front_end_command(base, "--json", "build", "--exe", "main.agc")
    with subprocess.Popen(command, cwd=tmp_path, env=vm_environment(), stderr=subprocess.PIPE) as process:
        seconds = 0
        while process.poll() is None:
            seconds += 1
            os.utime(base, (seconds, seconds))
        problem = json.loads(process.stderr.read())
    base.unlink()
    assert (process.returncode, problem["code"], os.listdir(tmp_path)) == (2, "BUILD-BASE", ["main.agc"])
    assert "again" in json.dumps(problem)


def test_an_output_that_exists_is_replaced(built, tmp_path):
    write_tree(tmp_path, {"main.agc": 'def main() -> Void\n  puts("up")\n  _ = IO.gets()\n  puts("down")\nend\n'})
    app = tmp_path / ("app" + SUFFIX)
    build = ["build", "--exe", "main.agc", "-o", "app"]
    if os.name == "posix":
        (tmp_path / "target").write_text("kept")
        app.symlink_to("target")
    assert agentica(tmp_path, *build).code == 0
    assert not app.is_symlink() and (os.name != "posix" or (tmp_path / "target").read_text() == "kept")
    with subprocess.Popen([app], env=vm_environment(), stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        assert process.stdout.readline().strip() == b"up"
        ran = app.stat().st_ino
        done = agentica(tmp_path, "--json", *build)
        # Always a new file: macOS keeps the signature of one that ran.
        assert WINDOWS or app.stat().st_ino != ran
        out, _ = process.communicate(b"\n")
    # Windows does not replace a file that runs.
    assert done.code == 0 or (WINDOWS and json.loads(done.stderr)["code"] == "BUILD-OUTPUT"), done
    assert (process.returncode, out.strip()) == (0, b"down")
    assert run([app], stdin="\n", env=vm_environment()).stdout == "up\ndown\n"
    remove(app)
    assert not list(tmp_path.glob("*.new-*"))


@host_only(WINDOWS, "a symbolic link needs a privilege on Windows")
def test_a_source_reached_through_a_link_has_the_name_of_its_import(tmp_path):
    write_tree(tmp_path, {
        "home/libs/far/x.agc": 'import Y from "../near/y"\n\ndef one() -> Int = Y.zero()\n',
        "home/libs/near/y.agc": "def zero() -> Int = 0\n",
        "home/other/in/z.agc": 'import W from "../../w"\n\ndef two(by: Int) -> Int = W.divide(by)\n',
        "home/w.agc": "def divide(by: Int) -> Int = 1 / by\n",
        "app/agentica.toml": 'name = "app"\n',
        "app/src/main.agc": ('import X from "pkg/far/x"\nimport {two} from "../linked/in/z"\n\n'
                             "def main() -> Void\n  puts(two(X.one()))\nend\n")})
    (tmp_path / "app" / "agc_libs").symlink_to(tmp_path / "home" / "libs")
    (tmp_path / "app" / "linked").symlink_to(tmp_path / "home" / "other")
    assert agentica(tmp_path / "app", "build", "--exe", "src/main.agc", "-o", "app").code == 0
    app = tmp_path / "app" / "app"
    program = program_of(app.read_bytes())
    got = run([app], env=vm_environment())
    app.unlink()
    assert b"home" not in program
    for name in (b"pkg/far/x.agc", b"pkg/near/y.agc", b"../linked/in/z.agc"):
        assert name in program
    assert got.code == 1 and "../w.agc:1:" in got.stderr


NATIVE = 'name = "demo"\n\n[native.demo]\n%s = ' % HERE
DEMO = 'extern "demo"\n  def cos(x: C.Double) -> C.Double\nend\n\ndef go() -> Float = cos(0.0)\n'


@NATIVE_CALLS
@pytest.mark.parametrize("manifest, code, expected", [
    (NATIVE + '{ system = ["%s"] }\n' % LIBM, DEMO, "BUILD-SYSTEM-LIBRARY"),
    (NATIVE + '{ file = "native/libdemo.so.1" }\n', DEMO, "BUILD-NATIVE"),
    ('name = "demo"\n', 'import Code from "std/code"\n\ndef go() -> Bool = Code.check("").ok?\n', "BUILD-CODE")],
    ids=["system", "file", "std/code"])
def test_a_package_used_in_place_follows_the_same_rules(tmp_path, manifest, code, expected):
    write_tree(tmp_path, {
        "demo/agentica.toml": manifest, "demo/demo.agc": code, "demo/native/libdemo.so.1": "x",
        "app/agentica.toml": 'name = "app"\n\n[dependencies]\ndemo = { path = "../demo" }\n',
        "app/agentica.lock": 'version = 1\n\n[[package]]\nname = "demo"\npath = "../demo"\n',
        "app/main.agc": 'import Demo from "pkg/demo/demo"\n\ndef main() -> Void\n  puts(Demo.go())\nend\n'})
    if os.name == "posix":
        # The usual link beside a library, with which the files of native/ cannot be listed.
        (tmp_path / "demo" / "native" / "libdemo.so").symlink_to("libdemo.so.1")
    done = agentica(tmp_path / "app", "--json", "build", "--exe", "main.agc", "-o", "out" + SUFFIX)
    problem = json.loads(done.stderr)
    assert (done.code, problem["code"]) == (0 if expected == "BUILD-SYSTEM-LIBRARY" else 1, expected)
    assert problem["file"].replace("\\", "/").endswith("demo/demo.agc")
    app = tmp_path / "app" / ("out" + SUFFIX)
    assert app.exists() == (done.code == 0)
    if app.exists():
        assert json.loads(done.stdout)["system_libraries"] == [LIBM]
        assert run([app], env=vm_environment()).stdout == "1.0\n"
        remove(app)


# A package that keeps its rows with a native driver when it opens, and else with one written in Agentica.
STORE = {
    "agentica.toml": 'name = "store"\n\n[native.store_c]\nbuild = { sources = ["native/store_c.c"] }\noptional = true\n'
                     '%s = { system = "store_c" }\n' % HERE,
    "native/store_c.c": "#error no compiler runs\n",
    "driver.agc": ('extern module "store_c"\n  def total(rows: List[Int]) -> Int\nend\n\n'
                   'def available?() -> Bool = Native.load("store_c").ok?\n'),
    "store.agc": ('import Driver from "driver"\n\ndef total(rows: List[Int]) -> Int\n'
                  "  return Driver.total(rows) if Driver.available?()\n\n  rows.sum\nend\n\n"
                  "def direct(rows: List[Int]) -> Int = Driver.total(rows)\n")}
# The host module is only declared, so the program runs without its host.
STORE_MAIN = ('import Store from "pkg/store/store"\n\nhost module Serial\n  def read() -> Int\nend\n\ndef main() -> Void\n  puts(Store.total([40, 2]))\n'
              "  puts(Store.direct([40, 2]))\nend\n")


@NATIVE_CALLS
def test_an_optional_native_module_is_left_out_and_the_package_takes_its_other_way(tmp_path):
    programs = []
    for folder in (tmp_path / "one", tmp_path / "two" / "deeper"):
        write_tree(folder / "store", STORE)
        write_tree(folder / "app", {
            "agentica.toml": 'name = "app"\n\n[dependencies]\nstore = { path = "../store" }\n',
            "agentica.lock": 'version = 1\n\n[[package]]\nname = "store"\npath = "../store"\n',
            "main.agc": STORE_MAIN})
        extra = {"LOCALAPPDATA" if WINDOWS else "XDG_CACHE_HOME": folder / "cache"}
        done = agentica(folder / "app", "--json", "build", "--exe", "main.agc", "-o", "out" + SUFFIX, **extra)
        warnings = [json.loads(line) for line in done.stderr.splitlines()]
        assert (done.code, [(w["code"], w["warning"]) for w in warnings]) == (0, [("BUILD-OPTIONAL-NATIVE", True)])
        assert "package store " in warnings[0]["message"] and " store_c," in warnings[0]["message"]
        assert json.loads(done.stdout)["system_libraries"] == [] and not (folder / "cache" / "agentica").exists()
        app = folder / "app" / ("out" + SUFFIX)
        programs.append(program_of(app.read_bytes()))
        got = run([app, "--json"], cwd=tmp_path, env=vm_environment())
        remove(app)
        # A call with no check before it fails as for a missing library.
        assert (got.code, got.stdout) == (1, "42\n") and "RUNTIME-NATIVE-LOAD" in got.stderr
    assert programs[0] == programs[1] and tmp_path.name.encode() not in programs[0]


# The program has a source with no text too: the prelude of `tally`.
SECRET = {
    "app/agentica.toml": 'name = "app"\n\n[dependencies]\nstore = { path = "../store" }\n',
    "app/agentica.lock": 'version = 1\n\n[[package]]\nname = "store"\npath = "../store"\n',
    "app/main.agc": ('import Store from "pkg/store/store"\nimport Queue from "std/queue"\n\n'
                     "# a comment of the program\ndef main() -> Void\n  waiting = Queue.from([[3].tally.size])\n"
                     '  puts("kept constant")\n  puts("ñ😀 #{Store.divide(Queue.size(waiting) - 1)}")\nend\n'),
    "store/agentica.toml": 'name = "store"\n',
    "store/store.agc": ("# a comment\tof the package, ñ😀\r\ndef divide(by: Int) -> Int\r\n"
                        "  found = 1 / by\r\n  found + 1\r\nend\r\n")}
SOURCE_LINES = ["a comment of the program", "waiting = Queue.from(", "a comment\tof the package", "found = 1 / by"]


def test_no_source_takes_the_text_out_and_an_error_keeps_its_place(tmp_path):
    for name, text in SECRET.items():
        (tmp_path / name).parent.mkdir(parents=True, exist_ok=True)
        (tmp_path / name).write_bytes(text.encode())
    queue = [line.strip() for line in (ROOT / "stdlib" / "queue.agc").read_text(encoding="utf-8").splitlines()]
    lines = SOURCE_LINES + [max((x for x in queue if x.startswith("#")), key=len),
                            max((x for x in queue if x and not x.startswith("#")), key=len)]
    programs, errors = [], []
    for words in ([], ["--no-source"], ["--no-source"]):
        done = agentica(tmp_path / "app", "build", "--exe", *words, "main.agc", "-o", "out")
        assert (done.code, done.stderr) == (0, "")
        app = tmp_path / "app" / ("out" + SUFFIX)
        programs.append(program_of(app.read_bytes()))
        got = run([app], env=vm_environment())
        remove(app)
        assert (got.code, got.stdout) == (1, "kept constant\n")
        errors.append(got.stderr.splitlines())
    assert [line.encode() in programs[0] for line in lines] == [True] * len(lines)
    assert [line.encode() in programs[1] for line in lines] == [False] * len(lines)
    assert b"kept constant" in programs[1] and programs[1] == programs[2]
    shown = errors[0].index("3 |   found = 1 / by")
    assert errors[0][0].startswith("pkg/store@") and ":3:" in errors[0][0]
    # The same error without the empty line, the source line and its mark.
    assert errors[1] == errors[0][:shown - 1] + errors[0][shown + 2:]


def test_no_source_goes_only_with_build(tmp_path):
    write_tree(tmp_path, {"main.agc": OK})
    for words in (["--no-source", "main.agc"], ["--no-source", "build", "--exe", "main.agc"],
                  ["compile", "--no-source", "main.agc"], ["compile", "main.agc", "-o", "x.agcb", "--no-source"],
                  ["run", "--no-source", "--", "x.agcb"], ["check", "--no-source", "main.agc"]):
        done = agentica(tmp_path, *words)
        assert (done.code, done.stdout) == (2, "") and "--no-source" in done.stderr.splitlines()[0 if words[0] != "check" else 1]
    assert os.listdir(tmp_path) == ["main.agc"]


# One function is compiled, one does not fit, and one has no loop.
MARKED = HEAD + """\
@Native(pure)
def unfit(n: Int) -> Int = [n].size

@Native(pure)
def plain(n: Int) -> Int = n + 1

""" + MARKED_MAIN.replace("puts(mixed(20_000))", "puts(mixed(20_000) + unfit(1) + plain(-2))")


def image_of(data):
    """The image of the kernels of a built file with no options."""
    program = program_of(data)
    size, _, _ = IMAGE_HEAD.unpack_from(program, 4)
    return program[4 + IMAGE_HEAD.size:][:size]


def run_alone(app, tmp_path):
    """A run where no compiler is found, and its `aot` trace."""
    log = tmp_path / "trace"
    got = run([app], cwd=tmp_path, env=vm_environment({
        "PATH": "", "CC": None, "AGENTICA_VM_TRACE": "aot", "AGENTICA_VM_TRACE_FILE": log}))
    return got, log.read_text(encoding="utf-8")


def test_a_built_file_runs_its_marked_functions_as_machine_code(tmp_path):
    projects = []
    for folder in (tmp_path / "one", tmp_path / "two" / "deeper"):
        folder.mkdir(parents=True)
        projects.append(Project(folder, MARKED))
    files, moved = [], tmp_path / ("moved" + SUFFIX)
    # The last build finds its library in the cache.
    for project in [*projects, projects[0]]:
        # Debug data has the paths of the build.
        result, _ = project.run("--json", "build", "--exe", "main.agc", "-o", "app", cc=project.compiler("builds", "-g"))
        assert result.code == 0 and project.builds() == 1, result
        assert [(one["code"], one["range"]["start"]["line"]) for one in notices(result)] == [("AOT-UNSUPPORTED", 15)]
        os.replace(project.base / ("app" + SUFFIX), moved)
        files.append(moved.read_bytes())
    assert image_of(files[0]) and files[0] == files[1] == files[2]
    assert os.fsencode(tmp_path.name) not in program_of(files[0])
    got, trace = run_alone(moved, tmp_path)
    remove(moved)
    assert got == project.run("main.agc")[0]._replace(stderr="") and got.stdout == OUTPUT
    assert "image taken" in trace and re.search("run entries=[1-9]", trace), trace


@pytest.mark.parametrize("flags, mode, words, why", [
    ([], "missing", [], "cannot start the C compiler"), ([], "fails", [], "failed with status 1 (AGENTICA_VM_TRACE=aot"),
    ([], "builds", ["-mavx2"], "-mavx2) asks for processor features"),
    ([], "builds", ["-Wa,-msse2"], "-Wa,-msse2) asks for processor features"), (["--deny-net"], "builds", [], "--deny-net"),
    (["--sandbox"], "builds", [], "--sandbox"), (["--aot=off"], "builds", [], None)])
def test_a_file_without_machine_code_says_why_and_runs_as_bytecode(tmp_path, flags, mode, words, why):
    if words and platform.machine().lower() not in ("x86_64", "amd64"):
        skip(SKIP_HOST_ONLY, "%s is an option for x86" % words[0])
    project = Project(tmp_path)
    cc = str(tmp_path / "missing") if mode == "missing" else project.compiler(mode, *words)
    result, _ = project.run(*flags, "--json", "build", "--exe", "main.agc", "-o", "app", cc=cc)
    assert (result.code, codes(result)) == (0, ["BUILD-AOT"] if why else []), result
    assert why is None or why in notices(result)[0]["message"], result
    if flags or mode == "missing" or "-Wa,-msse2" in words:
        assert project.calls("called") == 0
    else:
        assert project.builds() == 1
    app = tmp_path / ("app" + SUFFIX)
    got, trace = run_alone(app, tmp_path)
    remove(app)
    assert got == (0, OUTPUT, "") and "taken" not in trace, trace
