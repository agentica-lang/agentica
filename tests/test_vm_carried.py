"""A copy of the binary that carries a program (docs/vm/08-loader-and-cli.md, "The carried program").

The writer here is an independent peer of the VM's reader: it finds the slot by its magic and puts the options and the
bytecode at the end of the copy. Only the last copy is kept, since each is as large as the binary.
"""
import os
import struct
import subprocess
import sys
import zlib

import pytest

from tests.agentica_test import (ROOT, TARGET_OS, binary, compile_text, host_only, optional_tool, run, run_vm,
                                 vm_environment)

MAGIC = b"AGENTICA-CARRIED"
SLOT = struct.Struct("<QQII")
CUT = "its end is missing (the file was cut or stripped)"

ECHO = ('def main() -> Void\n  puts(System.program_name)\n  puts("args #{System.args()}")\n'
        '  puts("line #{IO.gets()}")\n  System.exit(3)\nend\n')
CRASH = "def main() -> Void\n  zero = System.args().length\n  puts(1 / zero)\nend\n"
SEED = "def main() -> Void\n  puts(Random.seed)\nend\n"
LOOP = "def main() -> Void\n  _i = 0\n  while true\n    _i += 1\n  end\nend\n"
SPAWN = ('def main() -> Void\n  r = Process.spawn_captured("x", [], Process.Options(timeout_ms: 5000))\n'
         '  puts(r.ok?)\n  puts(r.message)\nend\n')

MACOS = TARGET_OS == "darwin"
# The most bytes of a program here: on macOS it takes the place of one that the builder wrote.
ROOM = 1 << 20


class Carrier:
    """Writes copies of the binary with a program. Each write makes a new file: Linux may refuse to change one that ran
    (ETXTBSY) for some milliseconds after its process was waited for, while any other process reads its /proc entry."""

    def __init__(self, folder):
        self.folder = folder
        self.path = None
        self.count = 0
        self.written = []
        data = binary().read_bytes()
        assert data.count(MAGIC) == 1
        slot = data.index(MAGIC) + len(MAGIC)
        if MACOS:
            # The signature covers the program, so this is a file of the builder with room, changed and signed again.
            from tests.test_exe_macho import Writer
            [data] = Writer(folder).write([data], bytes(ROOM))
            assert isinstance(data, bytes), data
            self.offset = SLOT.unpack_from(data, slot)[0]
            self.head, self.tail, self.end = data[:slot], data[slot + SLOT.size:self.offset], data[self.offset:]
        else:
            self.head, self.tail, self.end = data[:slot], data[slot + SLOT.size:] + bytes(-len(data) % 16), b""
            self.offset = len(self.head) + SLOT.size + len(self.tail)

    def write(self, bytecode, *options, **changes):
        """Write the program; `changes` replace a field of the slot (offset, length, crc, format) or the payload."""
        words = b"".join(struct.pack("<I", len(word)) + word for word in (option.encode() for option in options))
        payload = changes.get("payload", struct.pack("<I", len(options)) + words + bytecode.read_bytes())
        slot = {"offset": self.offset, "length": len(payload), "crc": zlib.crc32(payload), "format": 1, **changes}
        self.clear()
        self.count += 1
        self.path = self.folder / ("app%d%s" % (self.count, ".exe" if TARGET_OS == "windows" else ""))
        self.written.append(self.path)
        with open(self.path, "wb") as file:
            file.write(self.head + SLOT.pack(slot["offset"], slot["length"], slot["crc"], slot["format"]))
            file.write(self.tail)
            assert len(payload) <= ROOM
            file.write(payload + self.end[len(payload):])
        self.path.chmod(0o755)
        if MACOS:
            signed = run(["codesign", "--force", "--sign", "-", self.path])
            assert signed.code == 0, signed
        return self.path

    def clear(self):
        """Remove the files written so far; Windows may hold one that just ran, which the next call removes."""
        for path in list(self.written):
            try:
                path.unlink()
                self.written.remove(path)
            except PermissionError:
                pass

    def refused(self, reason):
        """The copy says one line with `reason`, whatever its arguments, and is not the command line of agentica."""
        for words in ([], ["--version"], ["run", "--version"]):
            got = run([self.path, *words], env=vm_environment())
            assert (got.code, got.stdout) == (2, "")
            assert got.stderr == "%s: %s\n" % (self.path, reason)


@pytest.fixture(scope="module")
def carrier(tmp_path_factory):
    carrier = Carrier(tmp_path_factory.mktemp("carried ñ"))
    yield carrier
    carrier.clear()


@pytest.fixture
def compiled(tmp_path):
    return lambda text: compile_text(text, "main", tmp_path)


def test_the_binary_has_one_empty_slot():
    data = binary().read_bytes()
    assert data.count(MAGIC) == 1
    at = data.index(MAGIC) + len(MAGIC)
    assert data[at:at + SLOT.size] == bytes(SLOT.size)


@pytest.mark.parametrize("words", [
    [], ["--version"], ["-h"], ["run", "--version"], ["--guest", "1"], ["--front-end", "x"],
    ["--", "two words", "", "ñandú"]])
def test_every_word_after_the_name_belongs_to_the_program(carrier, compiled, words):
    bytecode = compiled(ECHO)
    app = carrier.write(bytecode)
    got = run([app, *words], stdin="typed\n", env=vm_environment())
    assert got == run_vm(bytecode, "--program-name", app, args=words, stdin="typed\n", env=vm_environment())
    assert got.code == 3


def test_the_name_is_the_first_word_and_the_file_is_found_without_it(carrier, compiled, tmp_path):
    app = carrier.write(compiled(ECHO))
    names = ["app"] + ([""] if os.name == "posix" else [])
    for name in names:
        got = subprocess.run([name, "x"], executable=app, cwd=tmp_path, input=b"", capture_output=True, timeout=60,
                             env=vm_environment())
        first = got.stdout.decode().splitlines()[0]
        assert (got.returncode, first, got.stderr) == (3, name or str(app), b"")


def test_a_runtime_error_is_the_one_of_agentica_run(carrier, compiled):
    bytecode = compiled(CRASH)
    got = run([carrier.write(bytecode)], env=vm_environment())
    assert got == run_vm(bytecode, env=vm_environment())
    assert got.code == 1 and "main.agc:3" in got.stderr


def test_the_fixed_options_apply_and_win_over_their_variables(carrier, compiled):
    app = carrier.write(compiled(SEED), "--seed", "77")
    assert run([app, "--seed", "5"], env=vm_environment())[:2] == (0, "77\n")
    app = carrier.write(compiled(SPAWN), "--deny-run")
    assert "denied: --deny-run" in run([app], env=vm_environment()).stdout
    app = carrier.write(compiled(LOOP), "--max-steps", "1000", "--json")
    assert '"RUNTIME-STEP-LIMIT"' in run([app], env=vm_environment()).stderr

    # Blocking output refuses more than one scheduler, so it shows which count the run took.
    four = vm_environment({"AGENTICA_SCHEDULERS": "4", "AGENTICA_VM_TEST_BLOCKING_OUTPUT": "1"})
    assert run([carrier.write(compiled(SEED))], env=four).code == 2
    assert run([carrier.write(compiled(SEED), "--schedulers", "1")], env=four).code == 0


@pytest.mark.parametrize("options", [
    ["--driver-pid", "1"], ["--embedded", "runner"], ["--session"], ["--program-name", "other"]])
def test_an_option_that_a_file_may_not_fix_is_refused(carrier, compiled, options):
    got = run([carrier.write(compiled(ECHO), *options)], env=vm_environment())
    assert (got.code, got.stdout) == (2, "")
    assert got.stderr.startswith("%s: " % carrier.path) and options[0] in got.stderr


@pytest.mark.parametrize("changes, reason", [
    ({"format": 2}, "its format is unknown"),
    ({"offset": 0, "length": 0, "crc": 1, "format": 0}, "its format is unknown"),
    ({"length": 1 << 40}, "it is larger than 256 MiB"),
    ({"offset": (1 << 64) - 8}, CUT),
    ({"crc": 1}, "its checksum is wrong"),
    ({"payload": b""}, "its options are not valid"),
    ({"payload": struct.pack("<I", 65) + bytes(400)}, "its options are not valid"),
    ({"payload": struct.pack("<II", 1, 1 << 31)}, "its options are not valid"),
])
def test_a_damaged_slot_or_program_is_one_clear_line(carrier, compiled, changes, reason):
    carrier.write(compiled(ECHO), **changes)
    carrier.refused("damaged program: " + reason)


def test_a_changed_program_is_one_clear_line(carrier, compiled):
    bytecode = compiled(ECHO)
    program = struct.pack("<I", 0) + bytecode.read_bytes()
    carrier.write(bytecode, payload=program[:-1] + bytes([program[-1] ^ 1]), crc=zlib.crc32(program))
    carrier.refused("damaged program: its checksum is wrong")


@host_only(MACOS, "a file that was cut has no signature and cannot get one, and macOS asks for one")
def test_a_cut_or_stripped_file_is_one_clear_line(carrier, compiled):
    bytecode = compiled(ECHO)
    whole = carrier.write(bytecode).stat().st_size
    for size in (whole - 1, carrier.offset):
        carrier.write(bytecode)
        os.truncate(carrier.path, size)
        carrier.refused("damaged program: " + CUT)

    if sys.platform == "linux" and TARGET_OS == "linux" and (strip := optional_tool("strip")):
        stripped = carrier.path.with_name("stripped")
        try:
            assert run([strip, "-o", stripped, carrier.write(bytecode)]).code == 0
            got = run([stripped, "--version"], env=vm_environment())
            assert got == (2, "", "%s: damaged program: %s\n" % (stripped, CUT))
        finally:
            stripped.unlink(missing_ok=True)


def test_bytecode_of_another_version_is_refused(carrier, tmp_path):
    source = compile_text(ECHO, "main", tmp_path)
    data = source.read_bytes()
    version = (ROOT / "VERSION").read_text().strip().encode()
    assert data[12:12 + len(version)] == version
    source.write_bytes(data[:12] + b"9" * len(version) + data[12 + len(version):])
    got = run([carrier.write(source)], env=vm_environment())
    assert (got.code, got.stdout) == (2, "")
    assert got.stderr.startswith("%s: invalid bytecode: " % carrier.path) and got.stderr.count("\n") == 1
