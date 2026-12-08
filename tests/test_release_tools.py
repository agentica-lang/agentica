"""The release archives: tools/release.py packs, verifies and collects exactly the five expected packages.

The real binaries and the extracted-package smoke run in release.yml (they need each system's tools). This test covers
what runs anywhere: a package holds the expected files once each, `collect` refuses a missing, an extra or a
duplicated archive, and the programs that `smoke` runs still pass `check` (a language change that breaks one fails in
its own PR, not at tag time). The signature check of tools/release-check.sh runs against stand-ins of the macOS tools.
"""
import importlib.util
import json
import os
import subprocess
import tarfile
import zipfile

import pytest

from tests.agentica_test import ROOT, cli, run, vm_environment


def load_release():
    spec = importlib.util.spec_from_file_location("agentica_release_tool", ROOT / "tools" / "release.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


release = load_release()

# The programs of `release.py smoke` are the module constants that define a `main`. BAD is the one meant to fail.
SMOKE_PROGRAMS = {
    name: source
    for name, source in vars(release).items()
    if name.isupper() and isinstance(source, str) and "def main" in source and name != "BAD"
}


@pytest.fixture
def archives(tmp_path):
    """One archive per platform, packed from a fake binary into its own folder."""
    binary = tmp_path / "agentica"
    binary.write_bytes(b"not a program")
    packed = {}
    for platform in release.PLATFORMS:
        folder = tmp_path / platform
        packed[platform] = release.package(platform, binary, folder)
    return tmp_path, packed


def test_each_package_holds_the_expected_files_once(archives):
    _, packed = archives
    assert sorted(release.PLATFORMS) == ["linux-arm64", "linux-x86_64", "macos-arm64", "macos-x86_64", "windows-x86_64"]
    for platform, path in packed.items():
        assert path.name == f"agentica-{release.version()}-{platform}." + ("zip" if "windows" in platform else "tar.gz")
        top = release.package_name(platform)
        names = sorted(name for name, kind in release.list_archive(path) if kind == "file")
        assert names == sorted(f"{top}/{member}" for member in release.expected_members(platform))
    assert "bin/agentica.exe" in release.expected_members("windows-x86_64")
    assert "bin/agentica" in release.expected_members("macos-arm64")
    with tarfile.open(packed["linux-x86_64"]) as archive:
        header = archive.extractfile(f"{release.package_name('linux-x86_64')}/include/agentica_native.h").read()
    assert header == (ROOT / "vm" / "agentica_native.h").read_bytes()


def with_member(source, target, info):
    """Copy a tar archive and add one more member."""
    with tarfile.open(source) as old, tarfile.open(target, "w:gz") as new:
        for member in old.getmembers():
            new.addfile(member, old.extractfile(member))
        new.addfile(info)


def test_a_package_with_an_extra_file_in_bin_is_refused(archives):
    tmp_path, packed = archives
    top = release.package_name("linux-x86_64")
    extra = tmp_path / "extra.tar.gz"
    with_member(packed["linux-x86_64"], extra, tarfile.TarInfo(f"{top}/bin/other"))
    with pytest.raises(SystemExit):
        release.verify_archive(extra, "linux-x86_64")


def test_a_package_with_a_link_or_a_device_is_refused(archives):
    tmp_path, packed = archives
    top = release.package_name("linux-x86_64")
    for kind in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.CHRTYPE):
        info = tarfile.TarInfo(f"{top}/bin/other")
        info.type, info.linkname = kind, "agentica"
        odd = tmp_path / "odd.tar.gz"
        with_member(packed["linux-x86_64"], odd, info)
        with pytest.raises(SystemExit):
            release.verify_archive(odd, "linux-x86_64")
    link = tmp_path / "link.zip"
    with zipfile.ZipFile(link, "w") as z:
        info = zipfile.ZipInfo(f"{release.package_name('windows-x86_64')}/bin/agentica.exe")
        info.external_attr = 0o120777 << 16
        z.writestr(info, "agentica")
    with pytest.raises(SystemExit):
        release.verify_archive(link, "windows-x86_64")


def test_the_same_binary_packs_to_the_same_bytes(tmp_path, monkeypatch):
    monkeypatch.setenv("SOURCE_DATE_EPOCH", "1700000000")
    binary = tmp_path / "agentica"
    binary.write_bytes(b"not a program")
    for platform in release.PLATFORMS:
        first = release.package(platform, binary, tmp_path / "one" / platform)
        second = release.package(platform, binary, tmp_path / "two" / platform)
        assert first.read_bytes() == second.read_bytes()


def gather(tmp_path, packed):
    """The archives laid out as the artifact download does: one folder per platform."""
    gathered = tmp_path / "gathered"
    for platform, path in packed.items():
        (gathered / f"agentica-{platform}").mkdir(parents=True)
        (gathered / f"agentica-{platform}" / path.name).write_bytes(path.read_bytes())
    return gathered


def test_collect_needs_exactly_the_five_archives(archives):
    tmp_path, packed = archives
    gathered = gather(tmp_path, packed)
    out = tmp_path / "release"
    release.collect(gathered, out)
    sums = (out / "SHA256SUMS").read_text(encoding="utf-8").splitlines()
    assert sorted(line.split("  ")[1] for line in sums) == sorted(p.name for p in packed.values())

    missing = gathered / "agentica-macos-arm64" / packed["macos-arm64"].name
    missing.unlink()
    with pytest.raises(SystemExit):
        release.collect(gathered, out)

    # The same archive from two artifacts must not be taken for one.
    (gathered / "agentica-macos-arm64" / packed["macos-arm64"].name).write_bytes(packed["macos-arm64"].read_bytes())
    (gathered / "agentica-other").mkdir()
    (gathered / "agentica-other" / packed["macos-arm64"].name).write_bytes(packed["macos-arm64"].read_bytes())
    with pytest.raises(SystemExit):
        release.collect(gathered, out)
    (gathered / "agentica-other" / packed["macos-arm64"].name).unlink()

    (gathered / "agentica-other" / "surprise.zip").write_bytes(b"x")
    with pytest.raises(SystemExit):
        release.collect(gathered, out)


def test_collect_leaves_out_macos_arm64_only_when_no_runner_took_its_job(archives):
    tmp_path, packed = archives
    gathered = gather(tmp_path, packed)
    out, notes, marker = tmp_path / "release", tmp_path / "notes.txt", tmp_path / "started"
    arm64 = gathered / "agentica-macos-arm64" / packed["macos-arm64"].name

    def listed():
        return sorted(line.split("  ")[1] for line in (out / "SHA256SUMS").read_text(encoding="utf-8").splitlines())

    def command(result, folder):
        return subprocess.run(
            ["python3", "-I", str(ROOT / "tools" / "release.py"), "collect", "--in", str(gathered), "--out", str(out),
             f"--macos-arm64={result}", "--macos-arm64-marker", str(folder), "--notes", str(notes)],
            capture_output=True, text=True, cwd=tmp_path)

    # No runner took the job (`abandoned` is what GitHub reports; `cancelled` is its other spelling), no marker: the
    # archive may be missing, and if it is there it is published.
    for result in ("abandoned", "cancelled"):
        release.collect(gathered, out, result, marker, notes)
        assert len(listed()) == 5 and notes.read_text(encoding="utf-8") == ""
    arm64.unlink()
    proc = command("abandoned", marker)
    assert proc.returncode == 0, proc.stderr
    assert listed() == sorted(p.name for platform, p in packed.items() if platform != "macos-arm64")
    assert notes.read_text(encoding="utf-8") == release.MISSING_NOTE + "\n"

    # A marker folder that exists but is empty (the download made it, found nothing) is also "never started".
    marker.mkdir()
    release.collect(gathered, out, "cancelled", marker, notes)
    assert len(listed()) == 4

    # Every other end of the job refuses without the archive: a build that failed, one that started and did not
    # finish (a timeout, a lost runner), one whose start nobody can show, and a result that nobody knows.
    (marker / "started.txt").write_text("started\n")
    for result, folder in (("success", marker), ("failure", marker), ("skipped", marker), ("cancelled", marker),
                           ("abandoned", marker), ("cancelled", None), ("abandoned", None), ("timed_out", tmp_path / "x"),
                           ("", tmp_path / "x")):
        with pytest.raises(SystemExit):
            release.collect(gathered, out, result, folder, notes)
    # ... and also with it: a job that did not finish is not trusted for the archive it uploaded.
    arm64.write_bytes(packed["macos-arm64"].read_bytes())
    for result in ("failure", "cancelled", "abandoned", "timed_out"):
        with pytest.raises(SystemExit):
            release.collect(gathered, out, result, marker, notes)

    # An unknown result is a refusal that names it (exit 1), not a usage error (exit 2).
    for result in ("timed_out", "", "-x"):
        proc = command(result, tmp_path / "x")
        assert proc.returncode == 1 and repr(result) in proc.stderr, proc.stderr

    # Every other platform stays required, even when the arm64 job never started.
    arm64.unlink()
    (marker / "started.txt").unlink()
    (gathered / "agentica-linux-arm64" / packed["linux-arm64"].name).unlink()
    with pytest.raises(SystemExit):
        release.collect(gathered, out, "abandoned", marker, notes)


def test_zip_members_keep_the_executable_bit(archives):
    _, packed = archives
    with zipfile.ZipFile(packed["windows-x86_64"]) as z:
        info = z.getinfo(f"{release.package_name('windows-x86_64')}/bin/agentica.exe")
    assert (info.external_attr >> 16) & 0o111


# Stand-ins of the macOS tools that the macho check calls, each printing what a good arm64 binary gives; codesign -d
# prints the CodeDirectory line of the case, on stderr as the real one does.
MACOS_TOOLS = {
    "uname": 'echo arm64',
    "lipo": 'echo arm64',
    "file": 'echo "Mach-O 64-bit executable arm64"',
    "vtool": 'printf "platform MACOS\\nminos 12.0\\n"',
    "otool": 'case "$1" in -L) printf "bin:\\n\\t/usr/lib/libSystem.B.dylib (x)\\n" ;; *) echo PIE ;; esac',
    "nm": 'printf "___stack_chk_fail\\n___memcpy_chk\\n"',
    "codesign": 'case "$1" in -d) [ -z "$CODESIGN_FLAGS" ] || echo "CodeDirectory v=20400 $CODESIGN_FLAGS" >&2 ;; esac',
}


@pytest.mark.parametrize(("flags", "passes"), [
    ("size=100 flags=0x2(adhoc) hashes=3+2", True),
    ("size=100 flags=0x10002(adhoc,runtime) hashes=3+2", False),
    ("size=100 flags=0x10002 hashes=3+2", False),
    ("", False),
])
def test_release_check_refuses_the_hardened_runtime(tmp_path, flags, passes):
    """The JIT seals pages with plain mprotect, which the hardened runtime refuses: a macOS binary signed with it
    fails the check, by the flag's name or by its bit alone, and so does one whose CodeDirectory flags are missing."""
    tools = tmp_path / "tools"
    tools.mkdir()
    for name, body in MACOS_TOOLS.items():
        (tools / name).write_text(f"#!/bin/sh\n{body}\n")
        (tools / name).chmod(0o755)
    lines = (ROOT / "vm/third_party/openssl/VERSION.dat").read_text().splitlines()
    numbers = dict(line.split("=", 1) for line in lines if "=" in line)
    openssl = f"{numbers['MAJOR']}.{numbers['MINOR']}.{numbers['PATCH']}"
    binary = tmp_path / "agentica"
    binary.write_text(f"#!/bin/sh\necho 'agentica (OpenSSL {openssl})'\n")
    binary.chmod(0o755)
    env = {**os.environ, "PATH": f"{tools}{os.pathsep}{os.environ['PATH']}", "CODESIGN_FLAGS": flags}
    proc = subprocess.run(["bash", str(ROOT / "tools/release-check.sh"), "macho", str(binary), "arm64", "12.0"],
                          env=env, capture_output=True, text=True)
    # Every case gets as far as the signature: the stand-ins pass the checks before it.
    assert "signature:" in proc.stdout, proc.stderr
    assert (proc.returncode == 0) == passes, proc.stderr


def test_the_smoke_programs_are_all_found():
    assert set(SMOKE_PROGRAMS) >= {"HELLO", "STD", "UNIT", "STEPS", "FILES", "PROCESS", "TCP", "JIT_LOOP", "HTTP_LOOP"}


@pytest.mark.parametrize("name", sorted(SMOKE_PROGRAMS))
def test_each_smoke_program_checks_clean(tmp_path, name):
    """release.yml runs these against the packaged binary only at tag time (CHECK-UNUSED-IMPORT broke STD once)."""
    (tmp_path / "smoke.agc").write_text(SMOKE_PROGRAMS[name], encoding="utf-8")
    result = run(cli() + ["--json", "check", "smoke.agc"], env=vm_environment(), cwd=tmp_path)
    assert (result.code, result.stderr) == (0, ""), result.stdout
    assert json.loads(result.stdout) == {"ok": True}


def test_the_builtin_help_of_the_smoke_check_matches_the_binary():
    """The smoke check runs only in release.yml: a rename of the help text (the receiver `s` to `string`) broke 0.31.0."""
    result = run(cli() + ["help", "String.split"], env=vm_environment())
    assert (result.code, release.HELP_SPLIT in result.stdout) == (0, True), result.stdout
