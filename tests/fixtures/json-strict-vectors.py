"""Writes tests/fixtures/vm/json-strict-vectors.stdin, the vectors that json-strict-vectors.agc checks.

The peer is Python's json module plus a small model of typed JSON written from
the rules, sharing no code with the VM: with strict: true, an object decoded as
a struct must have only the struct's keys. The keys of an object are checked in
their order before its fields are decoded, and the first unknown one is the
error "path.key: unknown key"; a Map field takes any key. It decodes each
document into the Config struct of the fixture and writes one line of four
fields joined by a tab (vector_row of json_typed_peer.py): the document, "ok" or
"error", the encoded struct or the message, and "same", "changed" or "-".

Run by hand: python3 tests/fixtures/json-strict-vectors.py
CI does not run it; commit both files when the vectors change.
"""

from pathlib import Path

from json_typed_peer import UNHANDLED, DecodeError, struct_codec, write_vectors

OUTPUT = Path(__file__).resolve().parent / "vm" / "json-strict-vectors.stdin"
HEADER = (
    "# json-strict-vectors.stdin: made by python3 tests/fixtures/json-strict-vectors.py "
    "(Python json module); do not edit by hand"
)

# The structs of json-strict-vectors.agc: (field, type) or (field, type, default).
STRUCTS = {
    "Server": [("host", "String"), ("timeout_ms", "Int", 1000)],
    "Config": [
        ("name", "String"),
        ("server", "Server"),
        ("replicas", ("list", "Server"), []),
        ("labels", ("map", "Int"), {}),
        ("backup", ("optional", "Server")),
    ],
}

SERVER = '"server": {"host": "a"}'

DOCUMENTS = [
    '{"name": "n", ' + SERVER + "}",
    '{"name": "n", "server": {"host": "a", "timeout_ms": 5}, "replicas": [{"host": "b"}], "labels": {"any key": 1},'
    ' "backup": {"host": "c"}}',
    '{"name": "n", "extra": 1, ' + SERVER + "}",
    '{"nmae": "n", ' + SERVER + "}",
    '{"name": "n", "server": {"host": "a", "timout_ms": 5}}',
    '{"name": "n", ' + SERVER + ', "replicas": [{"host": "b"}, {"host": "c", "port": 1}]}',
    '{"name": "n", ' + SERVER + ', "backup": {"host": "c", "zone": "z"}}',
    '{"name": "n", ' + SERVER + ', "backup": null}',
    '{"name": "n", ' + SERVER + ', "labels": {"name": 1, "server": 2, "x y": 3}}',
    '{"name": "n", ' + SERVER + ', "labels": {"a": "b"}}',
    '{"server": {"host": "a", "x": 1}}',
    '{"name": 1, "server": {"host": "a"}, "x": 1}',
    '{"x": 1, "name": 1, "server": {"host": "a"}}',
    '{"name": "n", "server": {"host": "a"}, "server": {"host": "b", "y": 1}}',
]


def known_keys(value, kind, path):
    """The strict rule, tried before the shared model decodes a struct: the first key that is not a field."""
    if kind in STRUCTS and isinstance(value, dict):
        fields = {field[0] for field in STRUCTS[kind]}
        for key in value:
            if key not in fields:
                raise DecodeError(f"{path}.{key}: unknown key" if path else f"{key}: unknown key")
    return UNHANDLED


decode, encode = struct_codec(STRUCTS, (known_keys, lambda value, kind: UNHANDLED))


def main():
    write_vectors(
        OUTPUT, HEADER, DOCUMENTS, lambda source: decode(source, "Config", ""), lambda value: encode(value, "Config")
    )


if __name__ == "__main__":
    main()
