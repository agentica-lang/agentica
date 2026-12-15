"""The `@Derive(...)` attribute above a struct (docs/grammar/05-syntax.md, 06-semantics.md), through the CLI.

The rows check programs with `--json check` and assert the code and the source text the range covers (and its start
when that text is not unique), never the message. What runs is the VM golden tests/fixtures/vm/derive-attribute.agc,
which prints each method next to the std/derive call it stands for; std/derive itself has its peers.
"""

import json

from tests.agentica_test import FIXTURES, cli, run, vm_environment
from tests.span_support import where
from tests.spec_support import Batch, assert_rule
from tests.test_spec_refs import answer as refs_answer, places
from tests.test_spec_type_at import answer as type_at_answer

IMPORT = 'import Derive from "std/derive"\n\n'
USER = "@Derive(to_map, key)\nstruct User\n  name: String\n  age: Int\nend\n\n"
MAKE = 'User(name: "a", age: 1)'


def main(*lines, head=USER, imports=""):
    return imports + head + "def main() -> Void\n" + "".join("  %s\n" % line for line in lines) + "end\n"


def other(main_lines, pub, head=""):
    """A main that imports the module `pub` as P, with no import of std/derive."""
    return {"main.agc": 'import P from "pub"\n\n' + head + "def main() -> Void\n"
            + "".join("  %s\n" % line for line in main_lines) + "end\n",
            "pub.agc": pub}


PUB = ("@Derive(to_map, key, from_map)\nstruct Pub\n  id: Int\nend\n\n"
       "def make() -> Pub = Pub(id: 1)\n")
CONN = ("@Derive(key, from_map)\nstruct Conn\n  id: Int\n\n  private\n\n  secret: String\nend\n\n"
        'def open() -> Conn = Conn(id: 1, secret: "s")\n\n'
        'def shown() -> String = open().key + Conn.from_map({}).ok?.to_s\n')
DOT = "@Derive(to_map, from_map)\nstruct Dot\n  x: Int\nend\n\n"
DOT_KEY = "@Derive(key)\nstruct Dot\n  x: Int\nend\n\n"
BOX = "@Derive(from_map)\nstruct Box[T]\n  value: T\nend\n\n"

# (name, program, code or None, the text the span covers or None, its start (line, column) or None)
CASES = [
    ("the methods of a struct", main("u = " + MAKE, "puts(u.to_map)", "puts(u.key)"), None, None, None),
    ("a method with parentheses", main("u = " + MAKE, "puts(u.key())"), None, None, None),
    ("a method with an argument", main("puts(%s.key(1))" % MAKE), "CHECK-ARITY", MAKE + ".key(1)", None),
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
     "CHECK-DUPLICATE-ATTRIBUTE", "Derive", (2, 2)),
    ("a duplicate derivation", main(head="@Derive(key, key)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-DUPLICATE-ATTRIBUTE", "key", (1, 14)),
    ("an unknown derivation", main(head="@Derive(key, to_json)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-DERIVATION", "to_json", None),
    ("an unknown attribute", main(head="@Derives(key)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-ATTRIBUTE", "Derives", None),
    ("a field named like a derivation", main(head="@Derive(to_map, key)\nstruct Dot\n  key: String\nend\n\n"),
     "CHECK-DERIVE-CLASH", "key", (1, 17)),
    ("no import of std/derive", main("puts(Dot(x: 1).key)", head="@Derive(key)\nstruct Dot\n  x: Int\nend\n\n"),
     None, None, None),
    ("an import of std/derive that only the attribute would use",
     main("puts(Dot(x: 1).key)", head="@Derive(key)\nstruct Dot\n  x: Int\nend\n\n", imports=IMPORT),
     "CHECK-UNUSED-IMPORT", "Derive", None),
    ("the attribute and the functions of std/derive", main("puts(Derive.key(%s) == %s.key)" % (MAKE, MAKE),
                                                           imports=IMPORT), None, None, None),
    ("the attribute binds no alias", main("puts(Derive.key(%s))" % MAKE), "CHECK-UNKNOWN-NAME",
     "Derive.key(%s)" % MAKE, None),
    ("a struct named Derive", main(head="struct Derive\n  x: Int\nend\n\n"), "CHECK-REDEFINED-NAME",
     "struct Derive\n  x: Int\nend\n", None),
    ("a module block named Derive", main(head="module Derive\nend\n\n"), "CHECK-REDEFINED-NAME", None, None),
    ("an alias Derive of another module",
     {"main.agc": 'import Derive from "pub"\n\ndef main() -> Void\n  puts(Derive.f())\nend\n',
      "pub.agc": "def f() -> Int = 1\n"}, "CHECK-REDEFINED-NAME", 'import Derive from "pub"\n', None),
    ("a struct imported as Derive",
     {"main.agc": 'import {Pub as Derive} from "pub"\n\ndef main() -> Void\n  puts(Derive(id: 1))\nend\n',
      "pub.agc": "struct Pub\n  id: Int\nend\n"}, "CHECK-REDEFINED-NAME", "Derive", None),
    ("an attribute above an enum", main(head="@Derive(key)\nenum Dot\n  A\nend\n\n"),
     "PARSE-ATTRIBUTE-PLACE", "@Derive(key)", None),
    ("an attribute above a function", main(head="@Derive(key)\ndef f() -> Int = 1\n\n"),
     "PARSE-ATTRIBUTE-PLACE", "@Derive(key)", None),
    ("a doc block between the attribute and the struct",
     main(head="@Derive(key)\n## A dot.\nstruct Dot\n  x: Int\nend\n\n"), "PARSE-ATTRIBUTE-PLACE", "@Derive(key)",
     None),
    ("a blank line between the attribute and the struct",
     main(head="@Derive(key)\n\nstruct Dot\n  x: Int\nend\n\n"), "PARSE-ATTRIBUTE-PLACE", "@Derive(key)", None),
    ("a comment line between the attribute and the struct",
     main(head="@Derive(key)\n# the key\nstruct Dot\n  x: Int\nend\n\n"), "PARSE-ATTRIBUTE-PLACE", "@Derive(key)",
     None),
    ("an attribute with no names", main(head="@Derive()\nstruct Dot\n  x: Int\nend\n\n"),
     "PARSE-UNEXPECTED-TOKEN", ")", None),
    ("an attribute on two lines", main(head="@Derive(\n  to_map,\n  key\n)\nstruct Dot\n  x: Int\nend\n\n"),
     "PARSE-UNEXPECTED-TOKEN", "to_map", (2, 3)),
    # A def cannot come before a struct (CHECK-DECL-ORDER), so an enum stands before the attribute.
    ("an enum and then an attribute in a module block",
     main("puts(M.Dot(x: 1).key)",
          head="module M\n  enum E\n    A\n  end\n\n  @Derive(key)\n  struct Dot\n    x: Int\n  end\nend\n\n"),
     None, None, None),
    ("an enum and then an attribute in a module block with no blank line",
     main(head="module M\n  enum E\n    A\n  end\n  @Derive(key)\n  struct Dot\n    x: Int\n  end\nend\n\n"),
     "PARSE-MISSING-BLANK-LINE", "@", (5, 3)),
    ("an alias of std/derive called next to the attribute",
     main("puts(D.key(%s) + %s.to_map.size.to_s)" % (MAKE, MAKE), imports='import D from "std/derive"\n\n'),
     None, None, None),
    ("an attribute with no parentheses", main(head="@Derive\nstruct Dot\n  x: Int\nend\n\n"),
     "PARSE-UNEXPECTED-TOKEN", "\n", (1, 8)),
    ("an instance variable", main("@count = 1", head=""), "PARSE-UNEXPECTED-TOKEN", "@", None),
    ("a method the struct does not derive", main("puts(Dot(x: 1).key)", head="struct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-FIELD", "Dot(x: 1).key", None),
    ("a derivation called with parentheses that the struct does not derive",
     main("puts(Dot(x: 1).key())", head="struct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-METHOD", "Dot(x: 1).key()", None),
    ("a derivation that the attribute of the struct does not list",
     main("puts(Dot(x: 1).key)", head="@Derive(to_map)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-FIELD", "Dot(x: 1).key", None),
    ("a field type std/derive does not support",
     main('puts(Post(tags: ["a"]).key)', head="@Derive(key)\nstruct Post\n  tags: List[String]\nend\n\n"),
     "CHECK-TYPE-MISMATCH", None, None),
    ("a public struct of another module", other(["puts(P.make().key)", "puts(P.make().to_map)"], PUB),
     None, None, None),
    ("the owner of a struct with private fields", other(["puts(P.shown())"], CONN), None, None, None),
    ("a struct with private fields in another module", other(["puts(P.open().key)"], CONN),
     "CHECK-PRIVATE-FIELD", "P.open()", None),
    ("from_map of a struct", main("back = Dot.from_map(Dot(x: 1).to_map)", "puts(back.unwrap!.x)", head=DOT),
     None, None, None),
    ("from_map under try",
     main("puts(read({}).ok?)", head=DOT + "def read(map: Map[String, String]) -> Result[Int]\n"
          "  dot = try Dot.from_map(map)\n  ok(dot.x)\nend\n\n"), None, None, None),
    ("from_map with the named argument", main('puts(Dot.from_map(map: {"x": "1"}).ok?)', head=DOT),
     None, None, None),
    ("from_map with no argument", main("puts(Dot.from_map().ok?)", head=DOT), "CHECK-ARITY", "Dot.from_map()",
     None),
    ("from_map of a value that is no map", main("puts(Dot.from_map(1).ok?)", head=DOT), "CHECK-TYPE-MISMATCH",
     "1", None),
    ("from_map with an expected type of another struct",
     main('found: Result[User] = Dot.from_map({"x": "1"})', head=USER + DOT), "CHECK-TYPE-MISMATCH",
     'Dot.from_map({"x": "1"})', None),
    ("from_map of a generic struct with type arguments", main('puts(Box[Int].from_map({"value": "1"}).ok?)',
                                                             head=BOX), None, None, None),
    ("from_map of a generic struct with an expected type",
     main('found: Result[Box[Int]] = Box.from_map({"value": "1"})', "puts(found.ok?)", head=BOX), None, None, None),
    ("from_map of a generic struct under try",
     main('puts(read({"value": "1"}).ok?)', head=BOX + "def read(map: Map[String, String]) -> Result[Int]\n"
          "  box: Box[Int] = try Box.from_map(map)\n  ok(box.value)\nend\n\n"), None, None, None),
    ("from_map of a generic struct with no type", main('found = Box.from_map({"value": "1"})', head=BOX),
     "CHECK-ENUM-TYPE-INFERENCE", 'Box.from_map({"value": "1"})', None),
    ("from_map of a struct inside a module block",
     main('puts(Shapes.Dot.from_map({"x": "1"}).ok?)',
          head="module Shapes\n  @Derive(from_map)\n  struct Dot\n    x: Int\n  end\nend\n\n"), None, None, None),
    ("from_map of a field type std/derive does not support",
     main("puts(Post.from_map({}).ok?)", head="@Derive(from_map)\nstruct Post\n  tags: List[String]\nend\n\n"),
     "CHECK-TYPE-MISMATCH", None, None),
    ("a field named from_map", main('puts(Dot.from_map({"from_map": "a"}).unwrap!.from_map)',
                                    head="@Derive(from_map)\nstruct Dot\n  from_map: String\nend\n\n"),
     None, None, None),
    ("from_map piped", main('puts(({"x": "1"} |> Dot.from_map()).ok?)', head=DOT), "CHECK-UNKNOWN-NAME",
     "Dot.from_map()", None),
    ("from_map as a pipe step on the type", main("puts(Dot |> from_map({}))", head=DOT), "CHECK-TYPE-MISMATCH",
     "Dot", (7, 8)),
    ("parse as a pipe step on the type", main('puts(Color |> parse("Red"))', head="enum Color\n  Red\nend\n\n"),
     "CHECK-TYPE-MISMATCH", "Color", (6, 8)),
    ("from_map as a function reference", main("f = &Dot.from_map", head=DOT), "CHECK-UNKNOWN-NAME", "&Dot.from_map",
     None),
    ("from_map as a bare statement", main("Dot.from_map({})", head=DOT), "CHECK-UNUSED-RESULT", "Dot.from_map({})",
     None),
    ("a function's Result as a bare statement",
     main("read()", head="def read() -> Result[Int] = ok(1)\n\n"), "CHECK-UNUSED-RESULT", "read()", None),
    ("from_map of a type alias", main("puts(D.from_map({}).ok?)", head=DOT + "type D = Dot\n\n"),
     "CHECK-UNKNOWN-METHOD", "D.from_map({})", None),
    ("from_map of a generic struct with an expected type of another generic struct",
     main('found: Result[Pair[Int]] = Box.from_map({"value": "1"})',
          head=BOX + "@Derive(from_map)\nstruct Pair[T]\n  left: T\nend\n\n"), "CHECK-TYPE-MISMATCH",
     'Box.from_map({"value": "1"})', None),
    ("from_map of a generic struct typed by a parameter",
     main('puts(take(Box.from_map({"value": "1"})))', head=BOX + "def take(found: Result[Box[Int]]) -> Bool = found.ok?\n\n"),
     None, None, None),
    ("from_map of a generic struct typed by a return",
     main("puts(make().ok?)", head=BOX + 'def make() -> Result[Box[Int]] = Box.from_map({"value": "1"})\n\n'),
     None, None, None),
    ("derived methods in generic functions",
     main('puts(read({"value": "1"}, 0).ok?)', "puts(k(Box(value: 2)))",
          head="@Derive(from_map, key)\nstruct Box[T]\n  value: T\nend\n\n"
          "def read[T](map: Map[String, String], seed: T) -> Result[Box[T]] = Box.from_map(map)\n\n"
          "def k[T](b: Box[T]) -> String = b.key\n\n"), None, None, None),
    ("from_map without parentheses", main("puts(Dot.from_map.ok?)", head=DOT), "CHECK-UNKNOWN-NAME", "Dot.from_map",
     None),
    ("from_map on a value", main("puts(Dot(x: 1).from_map({}).ok?)", head=DOT), "CHECK-UNKNOWN-METHOD",
     "Dot(x: 1).from_map({})", None),
    ("an attribute without from_map", main("puts(Dot.from_map({}).ok?)", head=DOT_KEY),
     "CHECK-UNKNOWN-METHOD", "Dot.from_map({})", None),
    ("from_map of a struct that derives nothing",
     main("puts(Dot.from_map({}).ok?)", head="struct Dot\n  x: Int\nend\n\n"), "CHECK-UNKNOWN-METHOD",
     "Dot.from_map({})", None),
    ("from_map of an enum", main("puts(Color.from_map({}).ok?)", head="enum Color\n  Red\nend\n\n"),
     "CHECK-UNKNOWN-METHOD", "Color.from_map({})", None),
    ("from_map of a public struct of another module", other(['puts(P.Pub.from_map({"id": "1"}).ok?)'], PUB),
     None, None, None),
    ("from_map in the owner of a struct with private fields", other(["puts(P.shown())"], CONN), None, None, None),
    ("from_map of a struct with private fields in another module", other(["puts(P.Conn.from_map({}).ok?)"], CONN),
     "CHECK-PRIVATE-FIELD", "P.Conn.from_map({})", None),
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
    if "does not list" in name:
        assert "add key to the @Derive(...)" in found["help"]
    if name == "an instance variable":
        assert "no instance variables" in found["help"]
    if name == "an attribute without from_map":
        assert "add from_map to the @Derive(...)" in found["help"]
    if name == "from_map of a struct that derives nothing":
        assert "@Derive(from_map)" in found["help"]
    if name in ("from_map piped", "from_map without parentheses"):
        assert "Dot.from_map(map), called with parentheses" in found["help"]
    if name == "from_map of a type alias":
        assert "D names Dot" in found["help"]
    if name == "from_map on a value":
        assert "Dot.from_map(map)" in found["help"]
    if name == "from_map of a generic struct with no type":
        assert "Box[" in found["help"]
    if code == "CHECK-TYPE-MISMATCH" and text is None:
        assert found["file"].endswith("derive.agc")


def test_the_golden_prints_each_method_as_its_std_derive_call():
    result = run(cli() + [str(FIXTURES / "vm" / "derive-attribute.agc")], env=vm_environment())
    assert result.code == 0, result.stderr
    lines = result.stdout.splitlines()
    assert len(lines) == 15
    assert [line.split(" ", 1)[0] for line in lines] == ["true"] * 15
    assert [line.split(": ", 1)[1] for line in lines[10:12]] == ["the field age is missing",
                                                                 'the field age: cannot convert "old" to Int']
    golden = json.loads((FIXTURES / "vm" / "derive-attribute.expected").read_text(encoding="utf-8"))
    assert result.stdout.split("\n") == golden["stdout"]


QUERIED = IMPORT + USER + "def main() -> Void\n  u = " + MAKE + "\n  puts(u.key)\n  puts(Derive.key(u))\nend\n"


def test_a_derived_method_is_defined_and_referenced_as_its_std_derive_function(tmp_path):
    (tmp_path / "main.agc").write_text(QUERIED, encoding="utf-8")
    found = type_at_answer(("main.agc", where(QUERIED, "u.key", 2)), cwd=tmp_path)
    assert (found["type"], found["definition"]["file"], found["definition"]["name"]) == ("String", "std/derive.agc",
                                                                                         "key")
    report = refs_answer(("main.agc", where(QUERIED, "u.key", 2)), cwd=tmp_path)
    assert places(report) == [("main.agc", *where(QUERIED, "u.key", 2), "call", "main"),
                              ("main.agc", *where(QUERIED, "key(u)"), "call", "main")]


FROM = (IMPORT + "@Derive(from_map)\nstruct User\n  name: String\nend\n\ndef main() -> Void\n"
        '  found = User.from_map({"name": "a"})\n  again: Result[User] = Derive.from_map({"name": "b"})\n'
        "  puts(found.ok? and again.ok?)\nend\n")


def test_from_map_is_defined_and_referenced_as_its_std_derive_function(tmp_path):
    (tmp_path / "main.agc").write_text(FROM, encoding="utf-8")
    found = type_at_answer(("main.agc", where(FROM, "from_map(")), cwd=tmp_path)
    assert (found["type"], found["definition"]["file"], found["definition"]["name"]) == ("Result[User]",
                                                                                         "std/derive.agc", "from_map")
    report = refs_answer(("main.agc", where(FROM, "from_map(")), cwd=tmp_path)
    assert places(report) == [("main.agc", *where(FROM, "from_map("), "call", "main"),
                              ("main.agc", *where(FROM, "from_map(", 0, 2), "call", "main")]
