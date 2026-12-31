"""The Mach-O file that carries a program (compiler/bytecode/exe_macho.agc), read back by an independent reader.

The bases are small files that this module makes. A file must be the base with a few numbers changed, the program in
__LINKEDIT and a signature whose page hashes are right; a base that breaks a rule is refused with a reason. On macOS
the real binary is a base too, and `codesign --verify --strict` judges the file. That it starts proves nothing about
its signature: a system without System Integrity Protection starts a wrong one.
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
SLOT = MAGIC + bytes(24)
ARM64, X86_64 = 0x0100000C, 0x01000007
PROGRAM = bytes(range(256)) * 20 + b"end"
OPTIONS = struct.pack("<I", 2) + struct.pack("<I", 11) + b"--max-depth" + struct.pack("<I", 1) + b"9"
# An image of kernels of size 0 (vm/carried.h).
NO_IMAGE = bytes(12)
NAME = "app ñ"
OLD_UUID = bytes(range(16))


def segment(name, memory, place, sections=()):
    parts = [struct.pack("<II16s4Q4I", 0x19, 72 + 80 * len(sections), name, *memory, *place, 7, 5, len(sections), 0)]
    parts += [struct.pack("<16s16sQQ8I", b"part", name, memory[0] + at, size, at, 0, 0, 0, 0, 0, 0, 0)
              for at, size in sections]
    return b"".join(parts)


def make_base(cpu, signed, room=16, slots=1, uuid=True, extra=(), names=b"symbols and strings"):
    """A file with the parts that the writer reads: __TEXT with the slot, __LINKEDIT and maybe a signature."""
    page = 0x4000 if cpu == ARM64 else 0x1000
    end = page + len(names) + -len(names) % 8
    after = [struct.pack("<6I", 0x02, 24, page, 0, page, len(names)), *extra]
    if uuid:
        after.append(struct.pack("<2I", 0x1B, 24) + OLD_UUID)
    if signed:
        after.append(struct.pack("<4I", 0x1D, 16, end, 300))
    length = 72 * 3 + 80 + sum(map(len, after))
    start = 32 + length + room
    text = bytes(10) + SLOT * slots + b"code"
    size = end - page + 300 if signed else len(names)
    commands = [
        segment(b"__PAGEZERO", (0, 0x100000000), (0, 0)),
        segment(b"__TEXT", (0x100000000, page), (0, page), [(start, len(text))]),
        segment(b"__LINKEDIT", (0x100000000 + page, page), (page, size)), *after]
    header = struct.pack("<8I", 0xFEEDFACF, cpu, 0, 2, len(commands), length, 0, 0)
    data = b"".join([header, *commands, bytes(room), text]).ljust(page, b"\0") + names
    return data.ljust(end, b"\0") + b"\xfa\xde\x0c\xc0".ljust(300, b"s") if signed else data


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


def uuid_of(data):
    """The place of the build UUID, and the UUID."""
    [at] = [at + 8 for at, kind, _ in commands_of(data)[0] if kind == 0x1B]
    return at, data[at:at + 16]


def read_back(data, base, program=PROGRAM, name=NAME):
    """Check the whole file against its base."""
    payload = OPTIONS + NO_IMAGE + program
    commands, segments = commands_of(data)
    old_commands, old_segments = commands_of(base)
    [(place, _, _)] = [command for command in commands if command[1] == 0x1D]
    limit, size = struct.unpack_from("<2I", data, place + 8)
    at, _, memory, offset, length = segments[b"__LINKEDIT"]
    page = 0x4000 if struct.unpack_from("<I", data, 4)[0] == ARM64 else 0x1000
    assert limit + size == offset + length == len(data)
    assert length <= memory < length + page and memory % page == 0

    slot = base.index(MAGIC) + 16
    start, count, crc, version = struct.unpack_from("<QQII", data, slot)
    assert (start % 16, count, crc, version) == (0, len(payload), zlib.crc32(payload), 2)
    assert data[start:start + count] == payload
    assert limit % 16 == size % 16 == 0 <= limit - start - count < 16 and not any(data[start + count:limit])

    # The UUID comes from the old one and the program, and says that it is a hash (version 8, RFC 9562).
    uuid, new = uuid_of(data)
    expected = bytearray(hashlib.sha256(base[uuid:uuid + 16] + payload).digest()[:16])
    expected[6], expected[8] = expected[6] & 0x0F | 0x80, expected[8] & 0x3F | 0x80
    assert new == expected

    # Without the changes it is the base, up to its old signature.
    signed = any(command[1] == 0x1D for command in old_commands)
    kept = struct.unpack_from("<I", base, place + 8)[0] if signed else len(base)
    for command, kind, _ in old_commands:
        if kind == 0x02:
            assert sum(struct.unpack_from("<2I", base, command + 16)) <= kept
    assert any(first <= slot - 16 and slot + 24 <= first + length
               for name_, (_, _, _, first, length) in old_segments.items() if name_ != b"__LINKEDIT")
    assert 0 <= start - kept < 16 and not any(data[kept:start])
    same = bytearray(data[:kept])
    for first, stop in ((at + 32, at + 40), (at + 48, at + 56), (place, place + 16), (slot, slot + 24), (16, 24),
                        (uuid, uuid + 16)):
        same[first:stop] = base[first:stop]
    assert bytes(same) == base[:kept]
    assert commands == old_commands + ([] if signed else [(place, 0x1D, 16)])

    # One SuperBlob with one CodeDirectory: version 0x20400, ad hoc, SHA-256 of pages of 4096 bytes.
    blob = data[limit:]
    magic, used, blobs, kind, first = struct.unpack_from(">5I", blob)
    assert (magic, blobs, kind, first) == (0xFADE0CC0, 1, 0, 20)
    directory = blob[20:used]
    fields = struct.unpack_from(">9I4B4I4Q", directory)
    hashes, pages = fields[4], fields[7]
    assert fields == (0xFADE0C02, used - 20, 0x20400, 2, hashes, 88, 0, -(-limit // 4096), limit, 32, 2, 0, 12,
                      0, 0, 0, 0, 0, 0, segments[b"__TEXT"][4], 1)
    assert directory[88:hashes] == name.encode() + b"\0"
    assert directory[hashes:] == b"".join(
        hashlib.sha256(data[k * 4096:min(k * 4096 + 4096, limit)]).digest() for k in range(pages))
    assert size - used < 16 and not any(blob[used:])


class Writer:
    def __init__(self, folder):
        self.folder = folder
        self.program = folder / "carry.agcb"
        done = run(cli() + ["compile", str(ROOT / "tests/fixtures/macho/carry.agc"), "-o", str(self.program)])
        assert done.code == 0, done

    def write(self, bases, program=PROGRAM, name=NAME):
        """The file of each base, or the reason why it is refused."""
        (self.folder / "name").write_bytes(name.encode())
        (self.folder / "program").write_bytes(program)
        files = ["base%d" % k for k in range(len(bases))]
        for file, base in zip(files, bases):
            (self.folder / file).write_bytes(base)
        done = run(cli() + ["run", "--", str(self.program), *files], cwd=self.folder, env=vm_environment())
        lines = done.stdout.splitlines()
        assert (done.code, done.stderr, len(lines)) == (0, "", len(bases))
        assert all(line == "made" or line.startswith("refused ") for line in lines), lines
        return [(self.folder / (file + ".out")).read_bytes() if line == "made" else line
                for file, line in zip(files, lines)]


@pytest.fixture(scope="module")
def writer(tmp_path_factory):
    return Writer(tmp_path_factory.mktemp("macho"))


GOOD = [make_base(ARM64, True), make_base(X86_64, True), make_base(X86_64, False), make_base(ARM64, False)]


def test_the_file_is_the_base_with_the_program_and_its_signature(writer):
    files = writer.write(GOOD)
    for base, file in zip(GOOD, files):
        assert isinstance(file, bytes), file
        read_back(file, base)
    assert writer.write(GOOD) == files
    others = writer.write(GOOD, PROGRAM + b"!")
    assert all(uuid_of(one)[1] != uuid_of(other)[1] for one, other in zip(files, others))


def test_a_base_that_breaks_a_rule_is_refused(writer):
    base, unsigned = GOOD[0], GOOD[2]
    text, linkedit = base.index(b"__TEXT") - 8, base.index(b"__LINKEDIT") - 8
    signature = 32 + struct.unpack_from("<I", base, 20)[0] - 16
    strings = base.index(struct.pack("<2I", 0x02, 24)) + 16
    slot = base.index(MAGIC)
    free = 32 + struct.unpack_from("<I", unsigned, 20)[0]
    kind, commands, last, place = "64-bit Mach-O", "load commands", "last segment", "no place"
    cut, start, outside = "it was cut", "does not start the file", "not in a segment"

    def put(at, form, *values, base=base):
        data = bytearray(base)
        struct.pack_into(form, data, at, *values)
        return bytes(data)

    # The signature that seems to start with __LINKEDIT.
    early = put(signature + 8, "<2I", 0x4000, len(base) - 0x4000)
    bad = {
        "empty": (b"", kind), "an ELF file": (b"\x7fELF" + bytes(100), kind),
        "universal": (b"\xca\xfe\xba\xbe" + base[4:], kind), "a library": (put(12, "<I", 6), kind),
        "another processor": (put(4, "<I", 7), "processor"),
        "commands only": (base[:100], commands), "many commands": (put(16, "<I", 0xFFFFFFFF), commands),
        "a command of no size": (put(36, "<I", 0), commands),
        "two signatures": (make_base(ARM64, True, extra=[struct.pack("<4I", 0x1D, 16, 0, 0)]), commands),
        "a short LC_UUID": (make_base(ARM64, True, uuid=False, extra=[struct.pack("<4I", 0x1B, 16, 0, 0)]), commands),
        "two UUIDs": (make_base(ARM64, True, extra=[struct.pack("<2I", 0x1B, 24) + OLD_UUID]), "one LC_UUID"),
        "no UUID": (make_base(ARM64, True, uuid=False), "one LC_UUID"),
        "no __LINKEDIT": (put(linkedit + 8, "<B", 0), "one __LINKEDIT"),
        "cut": (base[:-1], cut), "bytes after the signature": (base + b"x", cut),
        "a segment over __LINKEDIT": (put(linkedit + 24, "<Q", 0x100000000), last),
        "a size near 2^64": (put(linkedit + 48, "<Q", 2**64 - 1), cut),
        "__TEXT not at the start": (put(text + 40, "<Q", 8), start),
        "__TEXT shorter than the commands": (put(text + 48, "<Q", signature + 15), start),
        "a signature that ends early": (put(signature + 12, "<I", 299), "not at its end"),
        "a signature before __LINKEDIT": (put(signature + 8, "<2I", 0x3FF8, len(base) - 0x3FF8), "not at its end"),
        "a signature that starts early": (early, "does not start"),
        "strings in the signature": (put(strings + 4, "<I", 100), "string table"),
        "no slot": (make_base(ARM64, True, slots=0), place), "two slots": (make_base(ARM64, True, slots=2), place),
        "a slot in __LINKEDIT": (make_base(ARM64, True, slots=0, names=SLOT), outside),
        "a slot in the commands": (make_base(X86_64, False, room=40, slots=0).replace(OLD_UUID, MAGIC), outside),
        "a slot after its segment": (put(text + 48, "<Q", slot + 39), outside),
        "a program already": (put(slot + 16, "<Q", 1), "a program already"),
        "a file of the writer": (writer.write([base])[0], "a program already"),
        "no room for a signature": (make_base(X86_64, False, room=8), "no room"),
        "bytes after the commands": (put(free + 15, "<B", 1, base=unsigned), "no room"),
        "a short __TEXT": (put(text + 48, "<Q", free + 15, base=unsigned), "no room"),
    }
    got = writer.write([data for data, _ in bad.values()])
    wrong = [(name, answer[:80]) for (name, (_, part)), answer in zip(bad.items(), got)
             if isinstance(answer, bytes) or part not in answer]
    assert wrong == []
    for name in ("", "a\0b"):
        assert writer.write([base], name=name) == ["refused the name of the program is not valid"]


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


# The program and its options end near the end of a page, so the zeros and the last hash take every size.
LENGTHS = st.sampled_from([0, 1]) | st.integers(4096 - 80, 4096 + 16)
NAMES = st.sampled_from(["a", "x" * 255, "ñandú 🦜"]) | st.text(
    st.characters(exclude_characters="\0", exclude_categories=["Cs"]), min_size=1, max_size=40)


@given(st.lists(damaged(), min_size=1, max_size=20), LENGTHS, NAMES)
def test_a_damaged_base_is_refused_or_gives_a_whole_file(writer, bases, length, name):
    program = bytes(k % 251 for k in range(length))
    for base, file in zip(bases, writer.write(bases, program, name)):
        if isinstance(file, bytes):
            read_back(file, base, program, name)


@host_only(TARGET_OS != "darwin", "codesign is a program of macOS")
def test_codesign_accepts_the_real_binary_with_a_program(writer, tmp_path):
    text = 'def main() -> Void\n  puts("args #{System.args()}")\n  System.exit(3)\nend\n'
    program = compile_text(text, "main", tmp_path).read_bytes()
    base = binary().read_bytes()
    [file] = writer.write([base], program)
    assert isinstance(file, bytes), file
    read_back(file, base, program)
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
