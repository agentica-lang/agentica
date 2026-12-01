"""Bytes against Python's bytes, on generated inputs.

tests/fixtures/bytes-peer.agc answers one case a line: from_list, to_a, at, slice, take, drop, index, to_i, +,
Bytes.concat, `==` and `!=`, how many keys a Set and a Map keep (the hash and the key equality), `.bytes` on an interpolated string,
Bytes.concat of a list literal and a chain of `+`, and Bytes.build. The expected answers come from Python's bytes and set. The inputs
cover the empty value, one byte, every byte value, equal values that are separate objects, and values that differ in
one byte, in the length or in the last byte only.
"""
import random
import re

import pytest

from tests.agentica_test import FIXTURES, compile_agc, run_vm

SEED = 805
SIZES = [0, 1, 2, 3, 31, 32, 33, 255, 256, 1000]


@pytest.fixture(scope="module")
def peer(tmp_path_factory):
    return compile_agc(FIXTURES / "bytes-peer.agc", tmp_path_factory.mktemp("bytes") / "bytes-peer.agcb")


def answers(peer, lines, *flags):
    result = run_vm(peer, *flags, stdin="".join(line + "\n" for line in lines))
    assert result.code == 0, result.stderr
    found = result.stdout.split("\n")
    assert found.pop() == ""
    assert len(found) == len(lines)
    return found


def values(rng):
    """Byte strings of the sizes above, with every byte value among them, then near copies of the first ones."""
    made = [rng.randbytes(size) for size in SIZES]
    made.append(bytes(range(256)))
    made.append(bytes([0, 255]) * 3)
    for source in made[3:7]:
        flipped = bytearray(source)
        flipped[-1] ^= 1
        made.append(bytes(flipped))
        made.append(source[:-1])
        made.append(source + b"\x00")
    return made


def test_builders_and_cuts_match_python(peer):
    rng = random.Random(SEED)
    data = values(rng)
    lines = []
    expected = []
    for left in data:
        right = rng.choice(data)
        third = rng.choice(data)
        lines += [f"plus,{left.hex()},{right.hex()}", f"concat,{left.hex()},{right.hex()},{third.hex()}"]
        expected += [(left + right).hex(), (left + right + third).hex()]
        start = rng.randint(0, len(left))
        length = rng.randint(0, len(left) - start)
        count = rng.randint(0, len(left) + 3)
        lines += [f"slice,{left.hex()},{start},{length}", f"take,{left.hex()},{count}", f"drop,{left.hex()},{count}"]
        expected += [left[start:start + length].hex(), left[:count].hex(), left[count:].hex()]
        lines.append(f"to_a,{left.hex()}")
        expected.append(" ".join(str(byte) for byte in left))
        if left:
            index = rng.randrange(len(left))
            lines.append(f"at,{left.hex()},{index}")
            expected.append(f"{left[index]} {left[index]}")
    assert answers(peer, lines) == expected


def test_equality_and_keys_match_python(peer):
    rng = random.Random(SEED + 1)
    data = values(rng)
    lines = []
    expected = []
    for left in data:
        # A copy is a separate object with the same bytes; the others usually differ.
        for right in (bytes(bytearray(left)), rng.choice(data)):
            lines.append(f"equal,{left.hex()},{right.hex()}")
            expected.append(f"{str(left == right).lower()} {str(left != right).lower()}")
        group = [left, bytes(bytearray(left)), rng.choice(data), rng.choice(data)]
        lines.append("items," + ",".join(item.hex() for item in group))
        expected.append(f"{len(set(group))} {len(set(group))}")
    assert answers(peer, lines) == expected


def test_from_list_accepts_only_bytes(peer):
    rng = random.Random(SEED + 2)
    lines = ["from_list"]
    expected = [""]
    for size in SIZES[1:]:
        good = [rng.randrange(256) for _ in range(size)]
        lines.append("from_list," + ",".join(map(str, good)))
        expected.append(bytes(good).hex())
        for bad in (256, -1, 1 << 40):
            mixed = list(good)
            mixed[rng.randrange(size)] = bad
            lines.append("from_list," + ",".join(map(str, mixed)))
            expected.append("error")
    assert answers(peer, lines) == expected


def test_concat_of_a_literal_and_a_plus_chain_match_python(peer):
    """Up to 8 parts are joined from registers; 9 take the List and Bytes.plus paths. Empty parts are common, so one
    part that has bytes and none that has bytes are both covered."""
    rng = random.Random(SEED + 4)
    data = values(rng) + [b""] * 8
    lines = []
    expected = []
    for _ in range(300):
        p = [rng.choice(data) for _ in range(9)]
        lines.append("parts," + ",".join(part.hex() for part in p))
        made = [p[0], p[0] + p[1], b"".join(p[:8]), b"".join(p), p[0] + p[1] + p[2], b"".join(p), b"".join(p)]
        expected.append(" ".join(item.hex() for item in made))
    assert answers(peer, lines) == expected


def test_interpolated_bytes_match_python(peer):
    rng = random.Random(SEED + 3)
    edges = [0, 1, -1, 9, 10, -10, 99, 100, 2**63 - 1, -(2**63), 10**18, -(10**18)]
    numbers = edges + [rng.randint(-(2**63), 2**63 - 1) >> rng.randrange(64) for _ in range(200)]
    texts = ["", "x", "ñandú €", "a\r\nb", "😀" * 40]
    lines = []
    expected = []
    for first in numbers:
        second = rng.choice(numbers)
        text = rng.choice(texts)
        lines.append(f"text,{first},{second},{text.encode().hex()}")
        whole = f"${first}\r\n{second}:{text}".encode()
        expected.append(f"{whole.hex()} {str(first).encode().hex()}")
    assert answers(peer, lines) == expected


def test_bytes_build_matches_python(peer):
    """One RESP reply a line, so each build reuses the buffer the one before it left in the task; the sizes cross the
    first buffer, a growth and the largest buffer the task keeps."""
    rng = random.Random(SEED + 5)
    data = values(rng) + [rng.randbytes(40000), rng.randbytes(70000)]
    numbers = [0, -1, 2**63 - 1, -(2**63), 12345]
    texts = ["", "x", "ñandú €"]
    lines = []
    expected = []
    for _ in range(60):
        items = [rng.choice(data) for _ in range(rng.randrange(6))]
        number = rng.choice(numbers)
        text = rng.choice(texts)
        lines.append(",".join(["build", str(number), text.encode().hex()] + [item.hex() for item in items]))
        whole = b"*%d\r\n" % len(items)
        for item in items:
            whole += b"$%d\r\n" % len(item) + item + f"\r\n{number} {text}\r\n".encode()
        expected.append(whole.hex())
    assert answers(peer, lines) == expected


def ruby_index(data, byte, start):
    """Ruby's String#byteindex of one byte: a negative start counts from the end; a start outside finds nothing."""
    if start < 0:
        start += len(data)
    if not 0 <= byte <= 255 or not 0 <= start <= len(data):
        return "none"
    found = data.find(bytes([byte]), start)
    return "none" if found < 0 else str(found)


def int_of(text):
    if not re.fullmatch(rb"[+-]?[0-9]+", text):
        return "number.parse"
    n = int(text)
    return str(n) if -(2**63) <= n < 2**63 else "number.range"


def test_scans_match_python(peer):
    """count reads every byte with A[i] in a loop, which compiled code runs inline (`--jit always` compiles it on a
    JIT host); index and to_i cover negative starts, a start at or past the end, values that are not bytes, signs,
    and Ints at and past the 64-bit edges."""
    rng = random.Random(SEED + 6)
    data = values(rng) + [b"\r\n" * 40 + rng.randbytes(600)]
    lines = []
    expected = []
    for item in data:
        byte = rng.choice([0, 10, 13, 255, rng.randrange(256)])
        lines.append(f"count,{item.hex()},{byte}")
        expected.append(str(item.count(byte)))
        for start in (0, 1, -1, len(item), len(item) + 1, -len(item), -len(item) - 1, rng.randint(-300, 300)):
            needle = item[rng.randrange(len(item))] if item and rng.random() < 0.7 else rng.choice([-1, 256, 7])
            lines.append(f"index,{item.hex()},{needle},{start}")
            expected.append(ruby_index(item, needle, start))
    edges = [b"0", b"-0", b"+7", b"-", b"+", b"", b" 1", b"1 ", b"12a", b"\xff1", b"9223372036854775807",
             b"9223372036854775808", b"-9223372036854775808", b"-9223372036854775809", b"0009223372036854775807",
             b"99999999999999999999999"]
    numbers = edges + [str(rng.randint(-(2**64), 2**64) >> rng.randrange(66)).encode() for _ in range(200)]
    for text in numbers:
        head, tail = rng.randbytes(rng.randrange(4)), rng.randbytes(rng.randrange(4))
        whole = head + text + tail
        lines.append(f"to_i,{whole.hex()},{len(head)},{len(text)}")
        expected.append(int_of(text))
    assert answers(peer, lines) == expected
    assert answers(peer, lines, "--jit", "always") == expected
