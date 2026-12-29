"""The Mach-O file that carries a program (compiler/bytecode/exe_macho.agc), read back by an independent reader.

The bases are small files that this module makes. A file must be the base with a few numbers changed, the program in
__LINKEDIT and a signature whose page hashes are right; any other base is refused with a reason. On macOS the real
binary is a base too, and `codesign --verify --strict` judges the file. That it starts proves nothing about its
signature: a system without System Integrity Protection starts a wrong one.
"""
import hashlib
import shutil
import struct
import subprocess
import zlib
from importlib.util import find_spec

import pytest

from tests.agentica_test import (ROOT, TARGET_OS, binary, cli, compile_text, host_only, require, run, scaled,
                                 vm_environment)

require(find_spec("hypothesis") is not None, "hypothesis is required (poetry install --only test --no-root)")

from hypothesis import given, strategies as st  # noqa: E402

MAGIC = b"AGENTICA-CARRIED"
ARM64, X86_64 = 0x0100000C, 0x01000007
PROGRAM = bytes(range(256)) * 20 + b"end"
OPTIONS = struct.pack("<I", 2) + struct.pack("<I", 11) + b"--max-depth" + struct.pack("<I", 1) + b"9"
IDENTIFIER = "app ñ".encode()


def segment(name, memory, place, sections=()):
    parts = [struct.pack("<II16s4Q4I", 0x19, 72 + 80 * len(sections), name, *memory, *place, 7, 5, len(sections), 0)]
    parts += [struct.pack("<16s16sQQ8I", b"part", name, memory[0] + at, size, at, 0, 0, 0, 0, 0, 0, 0)
              for at, size in sections]
    return b"".join(parts)


def make_base(cpu, signed, room=16, **changes):
    """A file with the parts that the writer reads: __TEXT with the slot, __LINKEDIT and maybe a signature."""
    kinds = {"fat": 0xBEBAFECA, "slots": 1, "after": b"", **changes}
    page = 0x4000 if cpu == ARM64 else 0x1000
    commands = 72 * 3 + 80 + 24 + 16 * signed
    start = 32 + commands + room
    text = bytes(10) + (MAGIC + bytes(24)) * kinds["slots"] + b"code"
    names = b"symbols and strings"
    size = len(names) + (5 + 300 if signed else 0)
    linkedit = (0x100000000 + page, page), (page, size)
    parts = [
        struct.pack("<8I", 0xFEEDFACF, cpu, 0, 2, 4 + signed, commands, 0, 0),
        segment(b"__PAGEZERO", (0, 0x100000000), (0, 0)),
        segment(b"__TEXT", (0x100000000, page), (0, page), [(start, len(text))]),
        segment(b"__LINKEDIT", *linkedit),
        struct.pack("<6I", 0x1B, 24, 1, 2, 3, 4),
        struct.pack("<4I", 0x1D, 16, page + 24, 300) if signed else b"",
        bytes(room), text]
    data = b"".join(parts).ljust(page, b"\0") + names
    return data + (bytes(5) + b"s" * 300 if signed else b"") + kinds["after"]


def commands_of(data):
    """The load commands as (place, kind, size), and the segments by name as (place, memory, size, offset, size)."""
    magic, _, _, kind, count, length = struct.unpack_from("<6I", data)
    assert (magic, kind) == (0xFEEDFACF, 2)
    found, segments, at = [], {}, 32
    for _ in range(count):
        kind, size = struct.unpack_from("<2I", data, at)
        found.append((at, kind, size))
        if kind == 0x19:
            segments[data[at + 8:at + 24].rstrip(b"\0")] = (at, *struct.unpack_from("<4Q", data, at + 24))
        at += size
    assert at == 32 + length
    return found, segments


def read_back(data, base, payload=OPTIONS + PROGRAM):
    """Check the whole file against its base."""
    commands, segments = commands_of(data)
    old_commands, _ = commands_of(base)
    [(place, _, _)] = [command for command in commands if command[1] == 0x1D]
    limit, size = struct.unpack_from("<2I", data, place + 8)
    at, _, memory, offset, length = segments[b"__LINKEDIT"]
    page = 0x4000 if struct.unpack_from("<I", data, 4)[0] == ARM64 else 0x1000
    assert limit + size == offset + length == len(data)
    assert length <= memory < length + page and memory % page == 0

    slot = base.index(MAGIC) + 16
    program, count, crc, version = struct.unpack_from("<QQII", data, slot)
    assert (program % 16, count, crc, version) == (0, len(payload), zlib.crc32(payload), 1)
    assert data[program:program + count] == payload
    assert limit - program - count < 16 and not any(data[program + count:limit])

    # Without the changes it is the base, up to its old signature.
    signed = any(command[1] == 0x1D for command in old_commands)
    kept = struct.unpack_from("<I", base, place + 8)[0] if signed else len(base)
    assert program - kept < 16 and not any(data[kept:program])
    same = bytearray(data[:kept])
    for start, stop in ((at + 32, at + 40), (at + 48, at + 56), (place, place + 16), (slot, slot + 24), (16, 24)):
        same[start:stop] = base[start:stop]
    assert bytes(same) == base[:kept]
    assert commands == old_commands + ([] if signed else [(place, 0x1D, 16)])

    # One SuperBlob with one CodeDirectory: version 0x20400, ad hoc, SHA-256 of pages of 4096 bytes.
    blob = data[limit:]
    magic, used, blobs, kind, start = struct.unpack_from(">5I", blob)
    assert (magic, blobs, kind, start) == (0xFADE0CC0, 1, 0, 20)
    directory = blob[20:used]
    fields = struct.unpack_from(">9I4B4I4Q", directory)
    hashes, pages = fields[4], fields[7]
    assert fields == (0xFADE0C02, used - 20, 0x20400, 2, hashes, 88, 0, -(-limit // 4096), limit, 32, 2, 0, 12,
                      0, 0, 0, 0, 0, 0, segments[b"__TEXT"][4], 1)
    assert directory[88:hashes] == IDENTIFIER + b"\0"
    assert directory[hashes:] == b"".join(
        hashlib.sha256(data[k * 4096:min(k * 4096 + 4096, limit)]).digest() for k in range(pages))
    assert size - used < 16 and not any(blob[used:])


class Writer:
    def __init__(self, folder):
        self.folder = folder
        self.program = folder / "carry.agcb"
        done = run(cli() + ["compile", str(ROOT / "tests/fixtures/macho/carry.agc"), "-o", str(self.program)])
        assert done.code == 0, done

    def write(self, bases, program=PROGRAM):
        """The file of each base, or None for one that is refused."""
        (self.folder / "program").write_bytes(program)
        names = ["base%d" % k for k in range(len(bases))]
        for name, base in zip(names, bases):
            (self.folder / name).write_bytes(base)
        done = run(cli() + ["run", "--", str(self.program), *names], cwd=self.folder, env=vm_environment())
        lines = done.stdout.splitlines()
        assert (done.code, done.stderr, len(lines)) == (0, "", len(bases))
        assert all(line == "made" or line.startswith("refused it") or line.startswith("refused __LINKEDIT")
                   for line in lines), lines
        return [(self.folder / (name + ".out")).read_bytes() if line == "made" else None
                for name, line in zip(names, lines)]


@pytest.fixture(scope="module")
def writer(tmp_path_factory):
    return Writer(tmp_path_factory.mktemp("macho"))


GOOD = [make_base(ARM64, True), make_base(X86_64, True), make_base(X86_64, False), make_base(ARM64, False)]


def test_the_file_is_the_base_with_the_program_and_its_signature(writer):
    files = writer.write(GOOD)
    for base, file in zip(GOOD, files):
        assert file is not None
        read_back(file, base)
    assert writer.write(GOOD) == files


def test_a_base_with_another_layout_is_refused(writer):
    base = GOOD[0]
    linkedit = base.index(b"__LINKEDIT") - 8
    slot = base.index(MAGIC) + 16

    def put(at, form, *values):
        data = bytearray(base)
        struct.pack_into(form, data, at, *values)
        return bytes(data)

    bad = {
        "empty": b"", "an ELF file": b"\x7fELF" + bytes(100), "universal": b"\xca\xfe\xba\xbe" + base[4:],
        "another processor": put(4, "<I", 7), "a library": put(12, "<I", 6),
        "cut": base[:-1], "bytes after the signature": base + b"x", "commands only": base[:100],
        "no slot": make_base(ARM64, True, slots=0), "two slots": make_base(ARM64, True, slots=2),
        "a program already": put(slot, "<Q", 1), "a file of the writer": writer.write([base])[0],
        "many commands": put(16, "<I", 0xFFFFFFFF), "a command of no size": put(36, "<I", 0),
        "a segment over __LINKEDIT": put(linkedit + 24, "<Q", 0x100000000),
        "a size near 2^64": put(linkedit + 48, "<Q", 2**64 - 1), "no __LINKEDIT": put(linkedit + 8, "<B", 0),
        "no signature and no room": make_base(X86_64, False, room=8),
    }
    accepted = [name for name, file in zip(bad, writer.write(list(bad.values()))) if file is not None]
    assert accepted == []


NUMBERS = st.sampled_from([0, 1, 7, 8, 16, 24, 72, 152, 4096, 0x4000, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x19, 0x1D])


@st.composite
def damaged(draw):
    base = bytearray(draw(st.sampled_from(GOOD)))
    end = 32 + struct.unpack_from("<I", base, 20)[0] + 32
    for _ in range(draw(st.integers(0, 3))):
        at = draw(st.integers(0, end // 4 - 1)) * 4
        old = struct.unpack_from("<I", base, at)[0]
        near = st.integers(-16, 16).map(lambda step, old=old: (old + step) % 2**32)
        struct.pack_into("<I", base, at, draw(NUMBERS | near))
    if draw(st.booleans()):
        del base[draw(st.integers(0, len(base))):]
    return bytes(base)


@given(st.lists(damaged(), min_size=1, max_size=20))
def test_a_damaged_base_is_refused_or_gives_a_whole_file(writer, bases):
    for base, file in zip(bases, writer.write(bases)):
        if file is not None:
            read_back(file, base)


@host_only(TARGET_OS != "darwin", "codesign is a program of macOS")
def test_codesign_accepts_the_real_binary_with_a_program(writer, tmp_path):
    text = 'def main() -> Void\n  puts("args #{System.args()}")\n  System.exit(3)\nend\n'
    program = compile_text(text, "main", tmp_path).read_bytes()
    base = binary().read_bytes()
    [file] = writer.write([base], program)
    assert file is not None
    read_back(file, base, OPTIONS + program)
    path = tmp_path / "app"
    path.write_bytes(file)
    path.chmod(0o755)
    for again in (False, True):
        if again:
            subprocess.run([shutil.which("codesign"), "--force", "--sign", "-", path], check=True, timeout=scaled(60))
        done = run(["codesign", "--verify", "--strict", "--verbose=4", str(path)])
        assert done.code == 0, done
        done = run([str(path), "one"], env=vm_environment())
        assert (done.code, done.stdout, done.stderr) == (3, 'args ["one"]\n', "")
