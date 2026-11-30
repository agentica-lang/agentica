"""Zlib.crc32 against Python's binascii, on every system.

The checksum is the zlib CRC32 (RFC 1952, the ZIP polynomial): a pure
function of its bytes and seed, with no handle and no shared state.
The peer hashes what it reads on stdin with the seed of argv[0] ("none"
leaves the seed out, so the default of 0 applies), so the empty input, NUL
bytes, binary bytes and 1 MiB inputs all go through the same path as the
fixed check vector ("123456789" from seed 0 is 3421780262). Incremental
calls chain the previous result as the next seed; empty input returns the
seed unchanged, even 0xFFFFFFFF (zlib would reset an empty call to zero, so
the VM never hands it one).

The refusals are the call's error Result (a seed outside 0..4294967295,
more than 1 MiB of input), while a wrong type (a List[Int] too) or arity is
a checker diagnostic: the tests assert the code and the span, never the
message.
"""
import binascii
import random

import pytest

from tests.agentica_test import cli, compile_agc, run, run_vm, vm_environment

# The peer of every value case: argv[0] is the seed, stdin is the bytes.
CRC_PEER = (
    "def main() -> Void\n"
    "  seed_text = System.args()[0]\n"
    "  parts: List[Bytes] = []\n"
    "  chunk = IO.read_bytes(1048576).unwrap!\n"
    "  while chunk.size > 0\n"
    "    parts = parts.push(chunk)\n"
    "    chunk = IO.read_bytes(1048576).unwrap!\n"
    "  end\n"
    "  data = Bytes.concat(parts)\n"
    "  if seed_text == \"none\"\n"
    "    puts(Zlib.crc32(data).unwrap!)\n"
    "  else\n"
    "    puts(Zlib.crc32(data, seed_text.to_i!).unwrap!)\n"
    "  end\n"
    "end\n"
)

CAP_1MIB = 1048576
MAX_SEED = 4294967295


@pytest.fixture(scope="module")
def peer(tmp_path_factory):
    source = tmp_path_factory.mktemp("zlib-crc32") / "peer.agc"
    source.write_text(CRC_PEER, encoding="utf-8")
    return compile_agc(source, source.with_suffix(".agcb"))


def crc_of(peer, data, seed):
    result = run_vm(peer, args=[str(seed)], stdin=data)
    assert result.code == 0, result.stderr
    return int(result.stdout.strip())


# The check vector, the default seed, chaining and the empty input are tests/fixtures/vm/builtin-defaults.agc; the
# arity and the types are tests/test_spec_checker_defaults.py.
@pytest.mark.parametrize("size", [1, 1000, 65537, CAP_1MIB])
def test_crc32_matches_binascii(peer, size):
    data = random.Random(size).randbytes(size)
    assert crc_of(peer, data, 0) == binascii.crc32(data, 0) & 0xFFFFFFFF


@pytest.mark.parametrize("seed", [1, 3421780262, MAX_SEED])
def test_crc32_matches_binascii_at_many_seeds(peer, seed):
    data = random.Random(seed).randbytes(1000)
    assert crc_of(peer, data, seed) == binascii.crc32(data, seed) & 0xFFFFFFFF


@pytest.mark.parametrize("seed", [0, MAX_SEED])
def test_crc32_of_empty_input_returns_the_seed(peer, seed):
    assert crc_of(peer, b"", seed) == seed


# Prints the kind of the error of a call, or "ok".
KIND_OF = "def main() -> Void\n  case %s\n    ok(_) -> puts(\"ok\")\n    error(e) -> puts(e.kind)\n  end\nend\n"


def run_body(tmp_path, name, body):
    source = tmp_path / name
    source.write_text(body, encoding="utf-8")
    return run(cli() + [str(source)], env=vm_environment())


def test_crc32_rejects_a_seed_outside_0_to_2_to_the_32(tmp_path):
    for seed in ("-1", "4294967296", "99999999999"):
        result = run_body(tmp_path, "seed-%s.agc" % seed,
                          KIND_OF % ("Zlib.crc32(\"abc\".bytes, %s)" % seed))
        assert (result.code, result.stdout) == (0, "argument\n"), result.stderr


def test_crc32_rejects_more_than_1_mib_of_input(tmp_path):
    result = run_body(tmp_path, "huge.agc", KIND_OF % 'Zlib.crc32(Bytes.from_list(List.repeat(0, 1048576)).unwrap! + "a".bytes, 0)')
    assert (result.code, result.stdout) == (0, "zlib.too_large\n"), result.stderr


