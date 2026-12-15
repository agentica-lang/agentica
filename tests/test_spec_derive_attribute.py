"""The `@Derive(...)` attribute above a struct (docs/grammar/05-syntax.md, 06-semantics.md), through the CLI.

The rows check programs with `--json check` and assert the code and the source text the range covers (and its start
when that text is not unique), never the message. What runs is the VM golden tests/fixtures/vm/derive-attribute.agc,
which prints each method next to the std/derive call it stands for; std/derive itself has its peers.
"""

import json

from tests.agentica_test import FIXTURES, cli, run, vm_environment
from tests.spec_support import Batch, assert_rule

IMPORT = 'import Derive from "std/derive"\n\n'
USER = "@Derive(to_map, key)\nstruct User\n  name: String\n  age: Int\nend\n\n"
MAKE = 'User(name: "a", age: 1)'


def main(*lines, head=USER, imports=IMPORT):
    return imports + head + "def main() -> Void\n" + "".join("  %s\n" % line for line in lines) + "end\n"


def other(main_lines, pub, head=""):
    """A main that imports the module `pub` as P, with no import of std/derive."""
    return {"main.agc": 'import P from "pub"\n\n' + head + "def main() -> Void\n"
            + "".join("  %s\n" % line for line in main_lines) + "end\n",
            "pub.agc": pub}


PUB = (IMPORT + "@Derive(to_map, key)\nstruct Pub\n  id: Int\nend\n\n"
       "def make() -> Pub = Pub(id: 1)\n")
CONN = (IMPORT + "@Derive(key)\nstruct Conn\n  id: Int\n\n  private\n\n  secret: String\nend\n\n"
        'def open() -> Conn = Conn(id: 1, secret: "s")\n\ndef shown() -> String = open().key\n')

# (name, program, code or None, the text the span covers or None, its start (line, column) or None)
CASES = [
    ("the methods of a struct", main("u = " + MAKE, "puts(u.to_map)", "puts(u.key)"), None, None, None),
    ("a pipe and a safe call", main("u = " + MAKE, "puts(u |> key())", "maybe: Optional[User] = some(u)",
                                    "puts(maybe&.key)"), None, None, None),
    ("a generic struct",
     main("puts(Box(value: 1).key)", 'puts(Box(value: "a").to_map)',
          head="@Derive(to_map, key)\nstruct Box[T]\n  value: T\nend\n\n"), None, None, None),
    ("a struct inside a module block",
     main("puts(Shapes.Dot(x: 1).key)",
          head="module Shapes\n  @Derive(key)\n  struct Dot\n    x: Int\n  end\nend\n\n"), None, None, None),
    ("a doc block above the attribute",
     main("puts(Dot(x: 1).key)", head="## A dot.\n@Derive(key)\nstruct Dot\n  x: Int\nend\n\n"), None, None, None),
    ("a trailing comma", main("puts(Dot(x: 1).key)", head="@Derive(key,)\nstruct Dot\n  x: Int\nend\n\n"),
     None, None, None),
    ("two attributes", main(head="@Derive(key)\n@Derive(to_map)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-DUPLICATE-ATTRIBUTE", "Derive", (4, 2)),
    ("a duplicate derivation", main(head="@Derive(key, key)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-DUPLICATE-ATTRIBUTE", "key", (3, 14)),
    ("an unknown derivation", main(head="@Derive(key, to_json)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-DERIVATION", "to_json", None),
    ("from_map is not a derivation yet", main(head="@Derive(from_map)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-DERIVATION", "from_map", None),
    ("an unknown attribute", main(head="@Derives(key)\nstruct Dot\n  x: Int\nend\n\n", imports=""),
     "CHECK-UNKNOWN-ATTRIBUTE", "Derives", None),
    ("a field named like a derivation", main(head="@Derive(to_map, key)\nstruct Dot\n  key: String\nend\n\n"),
     "CHECK-DERIVE-CLASH", "key", (3, 17)),
    ("no import of std/derive", main("puts(Dot(x: 1).key)", head="@Derive(key)\nstruct Dot\n  x: Int\nend\n\n",
                                     imports=""), "CHECK-DERIVE-IMPORT", "Derive", None),
    ("an attribute above an enum", main(head="@Derive(key)\nenum Dot\n  A\nend\n\n"),
     "PARSE-ATTRIBUTE-PLACE", "@Derive(key)", None),
    ("an attribute above a function", main(head="@Derive(key)\ndef f() -> Int = 1\n\n"),
     "PARSE-ATTRIBUTE-PLACE", "@Derive(key)", None),
    ("a doc block between the attribute and the struct",
     main(head="@Derive(key)\n## A dot.\nstruct Dot\n  x: Int\nend\n\n"), "PARSE-ATTRIBUTE-PLACE", "@Derive(key)",
     None),
    ("an attribute with no names", main(head="@Derive()\nstruct Dot\n  x: Int\nend\n\n"),
     "PARSE-UNEXPECTED-TOKEN", ")", None),
    ("an attribute with no parentheses", main(head="@Derive\nstruct Dot\n  x: Int\nend\n\n"),
     "PARSE-UNEXPECTED-TOKEN", None, None),
    ("a method the struct does not derive", main("puts(Dot(x: 1).key)", head="struct Dot\n  x: Int\nend\n\n",
                                                      imports=""),
     "CHECK-UNKNOWN-FIELD", "Dot(x: 1).key", None),
    ("a derivation called with parentheses that the struct does not derive",
     main("puts(Dot(x: 1).key())", head="struct Dot\n  x: Int\nend\n\n", imports=""),
     "CHECK-UNKNOWN-METHOD", "Dot(x: 1).key()", None),
    ("a field type std/derive does not support",
     main('puts(Post(tags: ["a"]).key)', head="@Derive(key)\nstruct Post\n  tags: List[String]\nend\n\n"),
     "CHECK-TYPE-MISMATCH", None, None),
    ("a public struct of another module", other(["puts(P.make().key)", "puts(P.make().to_map)"], PUB),
     None, None, None),
    ("the owner of a struct with private fields", other(["puts(P.shown())"], CONN), None, None, None),
    ("a struct with private fields in another module", other(["puts(P.open().key)"], CONN),
     "CHECK-PRIVATE-FIELD", "P.open()", None),
]

batch = Batch()
checked = batch.fixture()


@batch.table(
    "name, source, code, text, start", CASES, program=lambda name, source, *_: source, ids=[row[0] for row in CASES]
)
def test_derive_attribute_rule(checked, name, source, code, text, start):
    found = checked(source)
    assert_rule(found, source if isinstance(source, str) else source["main.agc"], code, text)
    if start is not None:
        assert (found["range"]["start"]["line"], found["range"]["start"]["column"]) == start
    if "does not derive" in name:
        assert "@Derive(key)" in found["help"]
    if code == "CHECK-TYPE-MISMATCH":
        assert found["file"].endswith("derive.agc")


def test_the_golden_prints_each_method_as_its_std_derive_call():
    result = run(cli() + [str(FIXTURES / "vm" / "derive-attribute.agc")], env=vm_environment())
    assert result.code == 0, result.stderr
    lines = result.stdout.splitlines()
    assert len(lines) == 8
    assert [line.split(" ", 1)[0] for line in lines] == ["true"] * 8
    golden = json.loads((FIXTURES / "vm" / "derive-attribute.expected").read_text(encoding="utf-8"))
    assert result.stdout.split("\n") == golden["stdout"]
