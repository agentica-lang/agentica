"""std/derive: `to_map`, `from_map` and `key` over the fields of a struct, through the CLI.

The rows check programs with `--json check` (code and the text its span covers); the golden runs against Python and
Node peers; a Hypothesis property drives the round trip and the keys with generated values in one run each.
"""

import json

from hypothesis import given, settings, strategies as st

from tests.agentica_test import FIXTURES, PYTHON, cli, run, tool, vm_environment
from tests.spec_support import Batch, assert_rule

USER = ("struct User\n  name: String\n  age: Int\n  score: Float\n  admin: Bool\n  nick: Optional[String]\n"
        "  rank: Optional[Int]\n  ratio: Optional[Float]\n  flag: Optional[Bool]\nend\n\n")
MAKE = 'User(name: "a", age: 1, score: 0.5, admin: false, nick: none, rank: some(2), ratio: none, flag: some(true))'
CONN = ('struct Conn\n  id: Int\n\n  private\n\n  secret: String\nend\n\n'
        'def open() -> Conn = Conn(id: 1, secret: "s")\n\n')
POST = "struct Post\n  title: String\n  tags: List[String]\nend\n\n"
PUBLIC = {"main.agc": 'import Derive from "std/derive"\nimport P from "pub"\n\ndef main() -> Void\n'
                      '  puts(Derive.key(P.make()))\n  found: Result[P.Pub] = Derive.from_map({"id": "1", "name": "a"})\n'
                      "  puts(found.ok?)\nend\n",
          "pub.agc": 'struct Pub\n  id: Int\n  name: String\nend\n\ndef make() -> Pub = Pub(id: 1, name: "a")\n'}


def main(*lines, head=""):
    return 'import Derive from "std/derive"\n\n' + head + "def main() -> Void\n" + "".join(
        "  %s\n" % line for line in lines) + "end\n"


def stranger(line):
    """A main that calls std/derive on a value of another module's struct with a private field."""
    head = 'import Derive from "std/derive"\nimport C from "conn"\n\n'
    return {"main.agc": head + "def main() -> Void\n  %s\nend\n" % line,
            "conn.agc": CONN}


OWNER = {"main.agc": 'import C from "conn"\n\ndef main() -> Void\n  puts(C.shown())\nend\n',
         "conn.agc": 'import Derive from "std/derive"\n\n' + CONN
         + "def shown() -> String = Derive.key(open()) + Derive.to_map(open()).size.to_s\n"}


def wide(types, fields):
    """`types` structs of `fields` Int fields, each passed to Derive.key by one function."""
    structs = "".join("struct S%d\n" % index + "".join("  f%d: Int\n" % k for k in range(fields)) + "end\n\n"
                      for index in range(types))
    calls = ["puts(Derive.key(S%d(%s)))" % (index, ", ".join("f%d: 1" % k for k in range(fields)))
             for index in range(types)]
    return main(*calls, head=structs)


# (name, program, code or None, the text the span covers or None)
CASES = [
    ("every derivation of a public struct",
     main("u = " + MAKE, "back: Result[User] = Derive.from_map(Derive.to_map(u))",
          "puts(Derive.key(u) + back.unwrap!.name)", head=USER), None, None),
    ("to_map of a stranger's private struct", stranger("puts(Derive.to_map(C.open()))"), "CHECK-PRIVATE-FIELD",
     "C.open()"),
    ("key of a stranger's private struct", stranger("puts(Derive.key(C.open()))"), "CHECK-PRIVATE-FIELD", "C.open()"),
    ("from_map of a stranger's private struct",
     stranger("found: Result[C.Conn] = Derive.from_map({})\n  puts(found.ok?)"), "CHECK-PRIVATE-FIELD",
     "Derive.from_map({})"),
    ("the owner's private struct", OWNER, None, None),
    ("another module's public struct", PUBLIC, None, None),
    ("to_map of a field type it does not support", main('puts(Derive.to_map(Post(title: "t", tags: [])))', head=POST),
     "CHECK-TYPE-MISMATCH", None),
    ("key of a field type it does not support", main('puts(Derive.key(Post(title: "t", tags: [])))', head=POST),
     "CHECK-TYPE-MISMATCH", None),
    ("from_map of a field type it does not support",
     main("found: Result[Post] = Derive.from_map({})", "puts(found.ok?)", head=POST), "CHECK-TYPE-MISMATCH", None),
    ("a value that is no struct", main("puts(Derive.key(5))"), "CHECK-COMPTIME-STRUCT", "5"),
    ("many struct types within the budget", wide(20, 20), None, None),
    ("many struct types past the budget", wide(60, 120), "CHECK-EXPANSION-LIMIT", "main"),
]

batch = Batch()
checked = batch.fixture()


@batch.table(
    "name, source, code, text", CASES, program=lambda name, source, *_: source, ids=[row[0] for row in CASES]
)
def test_derive_rule(checked, name, source, code, text):
    found = checked(source)
    assert_rule(found, source if isinstance(source, str) else source["main.agc"], code, text)
    if "does not support" in name:
        # The problem is at the field's line in std/derive: a label names the field and the help the call.
        assert found["file"].endswith("derive.agc")
        assert [label["text"] for label in found["labels"]] == ['in the copy for field "tags" of Post']
        assert "asked for at main.agc:9:" in found["help"]


def test_the_golden_prints_what_the_python_and_node_peers_print():
    result = run(cli() + [str(FIXTURES / "vm" / "derive.agc")], env=vm_environment())
    assert result.code == 0, result.stderr
    python = run([PYTHON, str(FIXTURES / "derive-peer.py")])
    node = run([tool("node"), str(FIXTURES / "derive-peer.js")])
    assert (python.code, node.code) == (0, 0)
    assert result.stdout == python.stdout == node.stdout
    golden = json.loads((FIXTURES / "vm" / "derive.expected").read_text(encoding="utf-8"))
    assert result.stdout.split("\n") == golden["stdout"]


ROUND_TRIP = 'import Derive from "std/derive"\n\n' + USER + """def main() -> Void
  users = JSON.decode(IO.read(), List[User]).unwrap!
  for user in users
    back: Result[User] = Derive.from_map(Derive.to_map(user))
    puts("#{back.unwrap! == user} #{JSON.encode(Derive.key(user))}")
  end
end
"""

TEXT = st.lists(st.sampled_from(["a", "b", "|", ":", "1", "~", " ", "\u00f1", "\u00e9", "\U0001f44d\U0001f3fd"]),
                max_size=6).map("".join)
FLOAT = st.floats(allow_nan=False, allow_infinity=False)
USERS = st.lists(st.fixed_dictionaries({
    "name": TEXT,
    "age": st.integers(-(2 ** 63), 2 ** 63 - 1),
    "score": FLOAT,
    "admin": st.booleans(),
    "nick": st.none() | TEXT,
    "rank": st.none() | st.integers(-(2 ** 63), 2 ** 63 - 1),
    "ratio": st.none() | FLOAT,
    "flag": st.none() | st.booleans(),
}), min_size=1, max_size=40)


@settings(max_examples=40, deadline=None)
@given(USERS)
def test_from_map_inverts_to_map_and_keys_tell_values_apart(tmp_path_factory, users):
    program = tmp_path_factory.mktemp("derive") / "round.agc"
    program.write_text(ROUND_TRIP, encoding="utf-8")
    result = run(cli() + [str(program)], stdin=json.dumps(users), env=vm_environment())
    assert result.code == 0, result.stderr
    lines = result.stdout.splitlines()
    assert [line.split(" ", 1)[0] for line in lines] == ["true"] * len(users)
    keys = [json.loads(line.split(" ", 1)[1]) for line in lines]
    # -0.0 == 0.0, as in Agentica.
    values = [json.dumps({**user, "score": user["score"] + 0.0,
                          "ratio": None if user["ratio"] is None else user["ratio"] + 0.0}, sort_keys=True)
              for user in users]
    for left in range(len(users)):
        for right in range(len(users)):
            assert (keys[left] == keys[right]) == (values[left] == values[right])
