"""The `@Derive(...)` attribute above a struct and `@Derivation(...)` above a def (docs/grammar/05-syntax.md,
06-semantics.md), through the CLI.

The rows check programs with `--json check` and assert the code and the source text the range covers (and its start
when that text is not unique), never the message. What runs is the VM goldens tests/fixtures/vm/derive-attribute.agc,
which prints each method next to the std/derive call it stands for (std/derive itself has its peers), and
derivation.agc.
"""

import json

from tests.agentica_test import FIXTURES, ROOT, cli, run, vm_environment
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

YAML = ('@Derivation(to_yaml)\ndef to_yaml[T](value: T) -> String\n  lines: List[String] = []\n'
        '  comptime for field in T.members\n    lines = lines.push("#{field.name}: #{value[field]}")\n  end\n\n'
        '  lines.join("\\n")\nend\n\n')
YAML_DOT = "@Derive(to_yaml)\nstruct Dot\n  x: Int\nend\n\n"
BOX_YAML = "@Derive(to_yaml)\nstruct Box[T]\n  value: T\nend\n\nprivate\n\n" + YAML
SECRET_BOX = ("@Derive(to_yaml)\nstruct Box[T]\n  value: T\n\n  private\n\n  token: String\nend\n\n"
              'def make() -> Box[Int] = Box(value: 1, token: "t")\n\nprivate\n\n' + YAML)
ROWS = ('@Derivation(row)\ndef row_schema[T]() -> String\n  names: List[String] = []\n'
        '  comptime for field in T.members\n    names = names.push(field.name)\n  end\n\n  names.join(",")\nend\n\n'
        '@Derivation(row)\ndef from_row[T](row: Map[String, Int]) -> Result[T] = error("no row")\n\n')
ROW_DOT = "@Derive(row)\nstruct Dot\n  x: Int\nend\n\n"
ROW_BOX = "@Derive(row)\nstruct Box[T]\n  value: T\nend\n\n"
ROW_ALIAS = ROW_DOT + "type DotAlias = Dot\n\ntype Names = List[String]\n\n"
BLANK_BOX = ('@Derive(blank)\nstruct Box[T]\n  value: T\nend\n\n@Derivation(blank)\ndef blank[T]() -> Result[T] = error("x")\n\n'
             "def keep[U](b: Result[Box[U]], other: U) -> Int = 1\n\n")
SECRET_ROWS = ("@Derive(row)\nstruct Secret\n  id: Int\n\n  private\n\n  token: String\nend\n\n"
               "@Derive(row)\nstruct Open\n  id: Int\nend\n\nprivate\n\n" + ROWS)


ORM = ('@Derivation(row)\ndef to_row[T](value: T) -> String\n  names: List[String] = []\n'
       '  comptime for field in T.members\n    names = names.push("#{field.name}=#{value[field]}")\n  end\n\n'
       '  names.join(",")\nend\n\n@Derivation(row)\ndef row_schema[T]() -> String = "schema"\n\n'
       "def helper() -> Int = 1\n\nprivate\n\n"
       '@Derivation(secret)\ndef to_secret[T](value: T) -> String = "s"\n')
ORM_DOT = "@Derive(Orm.row, key)\nstruct Dot\n  x: Int\nend\n\n"


SECRET_ORM = ('import Orm from "orm"\n\n@Derive(Orm.row)\nstruct Sec\n  id: Int\n\n  private\n\n'
              '  token: String\nend\n\n'
              'def make() -> Sec = Sec(id: 1, token: "t")\n\ndef shown() -> String = make().to_row\n')


def orm(*lines, head=ORM_DOT, lib=ORM, imports='import Orm from "orm"\n\n'):
    """A main that imports the derivations of orm.agc as Orm, with `head` above main."""
    return {"main.agc": imports + head + "def main() -> Void\n" + "".join("  %s\n" % line for line in lines)
            + "end\n", "orm.agc": lib}


def with_yaml(*lines, head=YAML_DOT, functions=YAML):
    """A main after `head` and the derivations of the file, `functions`."""
    return main(*lines, head=head + functions)


def derivation(signature, name="text"):
    """A program whose one derivation, `name`, is the function `signature` with a body of one string."""
    return main(head='@Derivation(%s)\n%s = "x"\n\n' % (name, signature))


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
     "CHECK-UNKNOWN-ATTRIBUTE", "Derive", None),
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
    ("from_map of a generic struct typed by a later argument",
     main('puts(take(Box.from_map({"value": "1"}), 1))',
          head=BOX + "def take[U](found: Result[Box[U]], seed: U) -> Bool = found.ok?\n\n"), None, None, None),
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
    ("values of an enum called with parentheses", main("puts(Color.values())", head="enum Color\n  Red\nend\n\n"),
     "CHECK-UNKNOWN-NAME", "Color.values()", None),
    ("to_map in a program with no attribute", main("puts(Dot(x: 1).to_map)", head="struct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-FIELD", "Dot(x: 1).to_map", None),
    ("from_map of a public struct of another module", other(['puts(P.Pub.from_map({"id": "1"}).ok?)'], PUB),
     None, None, None),
    ("from_map in the owner of a struct with private fields", other(["puts(P.shown())"], CONN), None, None, None),
    ("from_map of a struct with private fields in another module", other(["puts(P.Conn.from_map({}).ok?)"], CONN),
     "CHECK-PRIVATE-FIELD", "P.Conn.from_map({})", None),
    # Derivations of the file (06-semantics.md, "Derivations").
    ("a derivation of the file", with_yaml("puts(Dot(x: 1).to_yaml)", "puts(Dot(x: 1).to_yaml())"), None, None, None),
    ("the function of a derivation called by name", with_yaml("puts(to_yaml(Dot(x: 1)))"), None, None, None),
    ("a derivation and std/derive", with_yaml("puts(Dot(x: 1).to_yaml + Dot(x: 1).key)",
                                         head="@Derive(to_yaml, key)\nstruct Dot\n  x: Int\nend\n\n"),
     None, None, None),
    ("two functions of one derivation",
     with_yaml("puts(Dot(x: 1).to_yaml)", "puts(Dot(x: 1).yaml_size)",
          functions=YAML + "@Derivation(to_yaml)\ndef yaml_size[T](value: T) -> Int = 1\n\n"), None, None, None),
    ("a doc block above the attribute", with_yaml("puts(Dot(x: 1).to_yaml)", functions="## YAML.\n" + YAML),
     None, None, None),
    ("a derived method of a generic struct in a generic function",
     with_yaml("puts(shown(Box(value: 1)))", head="@Derive(to_yaml)\nstruct Box[T]\n  value: T\nend\n\n",
          functions=YAML + "def shown[T](box: Box[T]) -> String = box.to_yaml\n\n"), None, None, None),
    ("a private derivation of another module", other(["puts(P.Dot(x: 1).to_yaml)"], YAML_DOT + "private\n\n" + YAML),
     None, None, None),
    ("a derived method of a generic struct of another module in a generic function",
     other(["puts(shown(P.Box(value: 1)))"], BOX_YAML,
           head="def shown[T](box: P.Box[T]) -> String = box.to_yaml\n\n"), None, None, None),
    ("a derived method of a generic struct that a generic function gets through another module",
     {"main.agc": 'import M from "mid"\n\ndef shown[T](value: T) -> String = M.boxed(value).to_yaml\n\n'
                  "def main() -> Void\n  puts(shown(1))\nend\n",
      "mid.agc": 'import P from "pub"\n\ndef boxed[T](value: T) -> P.Box[T] = P.Box(value: value)\n',
      "pub.agc": BOX_YAML}, None, None, None),
    ("a struct with private fields in a generic function that reads a member named like a derived method",
     {"main.agc": 'import S from "secret"\n\n@Derive(measure)\nstruct Box[T]\n  value: T\nend\n\n'
                  "@Derivation(measure)\ndef size[T](value: T) -> Int = 1\n\n"
                  "def count[T](items: List[T]) -> Int = items.size\n\n"
                  "def main() -> Void\n  puts(count([S.open()]))\nend\n",
      "secret.agc": CONN}, None, None, None),
    ("a derivation that reads the private fields of a struct of another module, in a generic function",
     other(["puts(shown(P.make()))"], SECRET_BOX, head="def shown[T](box: P.Box[T]) -> String = box.to_yaml\n\n"),
     "CHECK-PRIVATE-FIELD", "box", (3, 41)),
    ("a derived method named like a builtin method",
     main("puts([1, 2].size)", "puts(Box(value: 1).size)", "puts(sized(Box(value: 1)))",
          head="@Derive(measure)\nstruct Box[T]\n  value: T\nend\n\n@Derivation(measure)\n"
               "def size[T](value: T) -> Int = 1\n\ndef sized[T](box: Box[T]) -> Int = box.size\n\n"),
     None, None, None),
    ("a derivation inside a module block",
     with_yaml("puts(Shapes.Dot(x: 1).to_yaml)", head="",
          functions="module Shapes\n  @Derive(to_yaml)\n  struct Dot\n    x: Int\n  end\n\n"
          '  @Derivation(to_yaml)\n  def to_yaml[T](value: T) -> String = "y"\nend\n\n'), None, None, None),
    ("a derived method with an argument", with_yaml("puts(Dot(x: 1).to_yaml(1))"), "CHECK-ARITY",
     "Dot(x: 1).to_yaml(1)", None),
    ("a method of a derivation of the file, not derived",
     with_yaml("puts(Plain(x: 1).to_yaml)", head=YAML_DOT + "struct Plain\n  x: Int\nend\n\n"), "CHECK-UNKNOWN-FIELD",
     "Plain(x: 1).to_yaml", None),
    ("@Derive above a def", derivation("def f[T](value: T) -> String").replace("@Derivation(text)", "@Derive(key)"),
     "CHECK-UNKNOWN-ATTRIBUTE", "Derive", None),
    ("@Derivation above a struct", with_yaml(head="@Derivation(to_yaml)\nstruct Dot\n  x: Int\nend\n\n", functions=""),
     "CHECK-UNKNOWN-ATTRIBUTE", "Derivation", None),
    ("an unknown attribute above a def",
     derivation("def f[T](value: T) -> String").replace("@Derivation(text)", "@Derivations(text)"),
     "CHECK-UNKNOWN-ATTRIBUTE", "Derivations", None),
    ("two @Derivation on a def",
     with_yaml(head="", functions='@Derivation(a)\n@Derivation(b)\ndef f[T](value: T) -> String = "x"\n\n'),
     "CHECK-DUPLICATE-ATTRIBUTE", "Derivation", (2, 2)),
    ("two names in @Derivation",
     with_yaml(head="", functions='@Derivation(a, b)\ndef f[T](value: T) -> String = "x"\n\n'),
     "CHECK-DERIVATION-SHAPE", "b", None),
    ("no type parameter", derivation("def f(value: Int) -> String"), "CHECK-DERIVATION-SHAPE", "f", None),
    ("two type parameters", derivation("def f[T, U](value: T) -> String"), "CHECK-DERIVATION-SHAPE", "U", None),
    ("a second parameter", derivation("def f[T](value: T, indent: Int) -> String"), "CHECK-DERIVATION-SHAPE",
     "indent: Int", None),
    ("the value inside another type", derivation("def f[T](values: List[T]) -> String"), "CHECK-DERIVATION-SHAPE",
     "values: List[T]", None),
    ("no parameter of the type", derivation("def f[T](text: String) -> String"), None, None, None),
    ("a method named to_s", derivation("def to_s[T](value: T) -> String"), "CHECK-REDEFINED-NAME", "to_s", None),
    ("a method named inspect", derivation("def inspect[T](value: T) -> String"), "CHECK-REDEFINED-NAME", "inspect",
     None),
    ("a method named with", derivation("def with[T](value: T) -> String"), "CHECK-REDEFINED-NAME", "with", None),
    ("a method named call", derivation("def call[T](value: T) -> String"), "CHECK-REDEFINED-NAME", "call", None),
    ("a method of a value named like from_map", derivation("def from_map[T](value: T) -> String"),
     "CHECK-REDEFINED-NAME", "from_map", None),
    ("a derivation named like one of std/derive", derivation("def f[T](value: T) -> String", name="to_map"),
     "CHECK-REDEFINED-NAME", "to_map", None),
    ("a field named like a method of the derivation",
     with_yaml(head="@Derive(to_yaml)\nstruct Dot\n  to_yaml: Int\nend\n\n"), "CHECK-DERIVE-CLASH", "to_yaml", (1, 9)),
    ("two derivations that give one method",
     with_yaml(head="@Derive(key, yaml)\nstruct Dot\n  x: Int\nend\n\n",
          functions='@Derivation(yaml)\ndef key[T](value: T) -> String = "k"\n\n'),
     "CHECK-DERIVE-CLASH", "yaml", None),
    ("an unknown derivation", with_yaml(head="@Derive(to_yml)\nstruct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-DERIVATION", "to_yml", None),
    ("a struct named Derivation", with_yaml(head="struct Derivation\n  x: Int\nend\n\n", functions=""),
     "CHECK-REDEFINED-NAME", "struct Derivation\n  x: Int\nend\n", None),
    ("an import alias Derivation",
     {"main.agc": 'import Derivation from "other"\n\n' + main(),
      "other.agc": "def f() -> Int = 1\n"}, "CHECK-REDEFINED-NAME", None, None),
    # Derivations of the type (06-semantics.md, "Derivations").
    ("a derivation of the type",
     with_yaml("puts(Dot.row_schema)", "puts(Dot.row_schema())", "puts(Dot.from_row({}).ok?)", head=ROW_DOT,
               functions=ROWS), None, None, None),
    ("a derivation of the type of a generic struct",
     with_yaml("puts(Box[Int].row_schema)", "found: Result[Box[Int]] = Box.from_row({})", "puts(found.ok?)",
               head=ROW_BOX, functions=ROWS), None, None, None),
    ("a derivation of the type in a generic function",
     with_yaml("puts(schema(Box(value: 1)))", head=ROW_BOX,
               functions=ROWS + "def schema[T](box: Box[T]) -> String = Box[T].row_schema\n\n"), None, None, None),
    ("a derivation of the type of a struct of another module", other(["puts(P.Open.row_schema)"], SECRET_ROWS),
     None, None, None),
    ("a field named like a derivation of the type",
     with_yaml("puts(Dot.row_schema)", head="@Derive(row)\nstruct Dot\n  row_schema: Int\nend\n\n", functions=ROWS),
     None, None, None),
    ("a derivation of the type of a generic struct, without parentheses, as an argument",
     main("puts(keep(Box.blank, 1))", "puts(keep(Box.blank(), 1))", head=BLANK_BOX), None, None, None),
    ("the function of a derivation of the type called by name with an expected type",
     with_yaml("found: Result[Dot] = from_row({})", "puts(found.ok?)", head=ROW_DOT, functions=ROWS), None, None,
     None),
    ("a derivation of the type on a type alias of the struct",
     with_yaml("puts(DotAlias.row_schema)", head=ROW_ALIAS, functions=ROWS), "CHECK-UNKNOWN-METHOD",
     "DotAlias.row_schema", None),
    ("a derivation of the type with an argument on a type alias of the struct",
     with_yaml("puts(DotAlias.from_row({}).ok?)", head=ROW_ALIAS, functions=ROWS), "CHECK-UNKNOWN-METHOD",
     "DotAlias.from_row({})", None),
    ("a derivation of the type on a type alias of another module",
     other(["puts(P.DotAlias.row_schema)"], ROW_ALIAS + ROWS), "CHECK-UNKNOWN-METHOD", "P.DotAlias.row_schema", None),
    ("a derivation of the type with an argument on a type alias of another module",
     other(["puts(P.DotAlias.from_row({}).ok?)"], ROW_ALIAS + ROWS), "CHECK-UNKNOWN-METHOD",
     "P.DotAlias.from_row({})", None),
    ("a derivation of the type on a type alias of a type alias of the struct",
     with_yaml("puts(Outer.row_schema)", "puts(Outer.from_row({}).ok?)",
               head=ROW_DOT + "type Inner = Dot\n\ntype Outer = Inner\n\n", functions=ROWS),
     "CHECK-UNKNOWN-METHOD", "Outer.row_schema", None),
    ("a derivation of the type on a re-exported type alias",
     {"main.agc": 'import {DotAlias} from "mid"\n\n' + main("puts(DotAlias.row_schema)", head=""),
      "mid.agc": 'import P from "pub"\n\nexport P.DotAlias\n', "pub.agc": ROW_ALIAS + ROWS},
     "CHECK-UNKNOWN-METHOD", "DotAlias.row_schema", None),
    ("a call on a type alias of a list", with_yaml("puts(Names.foo(1))", head=ROW_ALIAS, functions=ROWS),
     "CHECK-UNKNOWN-NAME", "Names.foo(1)", None),
    ("a method of a value called on the struct's name",
     with_yaml("puts(Dot.to_yaml)"), "CHECK-UNKNOWN-METHOD", "Dot.to_yaml", None),
    ("a derivation of the type of a generic struct with no type",
     with_yaml("puts(Box.row_schema)", head=ROW_BOX, functions=ROWS), "CHECK-ENUM-TYPE-INFERENCE", "Box.row_schema",
     None),
    ("the function of a derivation of the type called by name",
     with_yaml("puts(row_schema())", head=ROW_DOT, functions=ROWS), "CHECK-ENUM-TYPE-INFERENCE", "row_schema()", None),
    ("a derivation of the type with an argument too many",
     with_yaml("puts(Dot.row_schema(1))", head=ROW_DOT, functions=ROWS), "CHECK-ARITY", "Dot.row_schema(1)", None),
    ("a derivation of the type with a parameter, without parentheses",
     with_yaml("puts(Dot.from_row.ok?)", head=ROW_DOT, functions=ROWS), "CHECK-UNKNOWN-NAME", "Dot.from_row", None),
    ("a derivation of the type on a value",
     with_yaml("puts(Dot(x: 1).row_schema)", head=ROW_DOT, functions=ROWS), "CHECK-UNKNOWN-FIELD",
     "Dot(x: 1).row_schema", None),
    ("a call on a struct's name that no derivation gives",
     with_yaml("puts(Dot.nope(1))", head=ROW_DOT, functions=ROWS), "CHECK-UNKNOWN-METHOD", "Dot.nope(1)", None),
    ("a member of a struct's name that no derivation gives",
     with_yaml("puts(Dot.nope)", head=ROW_DOT, functions=ROWS), "CHECK-UNKNOWN-METHOD", "Dot.nope", None),
    ("a call on an enum's name", main("puts(Color.nope(1))", head="enum Color\n  Red\nend\n\n"),
     "CHECK-UNKNOWN-NAME", "Color.nope(1)", None),
    ("a derivation of the type of a struct with private fields in another module",
     other(["puts(P.Secret.row_schema)"], SECRET_ROWS), "CHECK-PRIVATE-FIELD", "P.Secret.row_schema", None),
    ("a derivation of the type named members", derivation("def members[T]() -> String"), "CHECK-REDEFINED-NAME",
     "members", None),
    ("a derivation of the type named parse", derivation("def parse[T](text: String) -> String"),
     "CHECK-REDEFINED-NAME", "parse", None),
    ("a derivation of the type named like a method of a value of std/derive", derivation("def key[T]() -> String"),
     "CHECK-REDEFINED-NAME", "key", None),
    ("two derivations that give one name on both receivers",
     main(head='module A\n  @Derivation(a)\n  def to_row[T](value: T) -> String = "x"\nend\n\n'
               'module B\n  @Derivation(b)\n  def to_row[T]() -> String = "x"\nend\n\n'),
     "CHECK-REDEFINED-NAME", "to_row", (8, 7)),
    ("two derivations that give one method of the type",
     main(head="@Derive(from_map, rows)\nstruct Dot\n  x: Int\nend\n\n"
               '@Derivation(rows)\ndef from_map[T]() -> String = "x"\n\n'),
     "CHECK-DERIVE-CLASH", "rows", None),
    # Derivations of another module (06-semantics.md, "Derivations").
    ("a derivation of another module", orm("puts(Dot(x: 1).to_row)", "puts(Dot.row_schema)", "puts(Dot(x: 1).key)"),
     None, None, None),
    ("a derivation of another module with spaces around the dot",
     orm("puts(Dot(x: 1).to_row)", head=ORM_DOT.replace("Orm.row", "Orm . row")), None, None, None),
    ("a derivation of another module, its function called by name",
     orm("puts(Orm.to_row(Dot(x: 1)) == Dot(x: 1).to_row)"), None, None, None),
    ("a derivation of another module on a generic struct in a generic function",
     orm("puts(shown(Box(value: 1)))",
         head="@Derive(Orm.row)\nstruct Box[T]\n  value: T\nend\n\n"
              "def shown[T](box: Box[T]) -> String = box.to_row + Box[T].row_schema\n\n"), None, None, None),
    ("a struct that derives a derivation of a third module",
     {"main.agc": 'import P from "pub"\n\ndef main() -> Void\n  puts(P.Dot(x: 1).to_row + P.Dot.row_schema)\nend\n',
      "pub.agc": 'import Orm from "orm"\n\n' + ORM_DOT, "orm.agc": ORM}, None, None, None),
    ("a derivation of a module block", main("puts(Dot(x: 1).to_row)", head=ORM_DOT.replace(", key", "")
                                            + 'module Orm\n  @Derivation(row)\n  def to_row[T](value: T) -> String = "r"\nend\n\n'),
     None, None, None),
    ("a private derivation of a module block",
     main("puts(Dot(x: 1).to_row)", head=ORM_DOT.replace(", key", "")
          + 'module Orm\n  def f() -> Int = 1\n\n  private\n\n'
          + '  @Derivation(row)\n  def to_row[T](value: T) -> String = "r"\nend\n\n'),
     "CHECK-IMPORT-NAME", "row", None),
    ("a derivation through a module that re-exports its function",
     {"main.agc": 'import Mid from "mid"\n\n@Derive(Mid.row)\nstruct Dot\n  x: Int\nend\n\n'
                  "def main() -> Void\nend\n",
      "mid.agc": 'import Orm from "orm"\n\nexport Orm.to_row\n', "orm.agc": ORM}, "CHECK-UNKNOWN-DERIVATION", "row",
     None),
    ("a derived method of another module's group missing from the struct",
     orm("puts(Orm.helper())", "puts(Dot(x: 1).to_row)", head="struct Dot\n  x: Int\nend\n\n"),
     "CHECK-UNKNOWN-FIELD", "Dot(x: 1).to_row", None),
    ("a derived method of a group that the module cannot name",
     {"main.agc": 'import P from "pub"\n\nstruct Dot\n  x: Int\nend\n\n'
                  "def main() -> Void\n  puts(P.Dot(x: 1).to_row)\n  puts(Dot(x: 1).to_row)\nend\n",
      "pub.agc": 'import Orm from "orm"\n\n' + ORM_DOT, "orm.agc": ORM}, "CHECK-UNKNOWN-FIELD", "Dot(x: 1).to_row",
     (9, 8)),
    ("a bare name of a group of another module",
     orm("puts(Orm.helper())", head=ORM_DOT.replace("Orm.row", "row")), "CHECK-UNKNOWN-DERIVATION", "row", None),
    ("one derivation through two aliases",
     orm(head=ORM_DOT.replace("Orm.row, key", "A.row, B.row"),
         imports='import A from "orm"\nimport B from "orm"\n\n'),
     "CHECK-DUPLICATE-ATTRIBUTE", "B.row", None),
    ("a derived method of another module's group on a generic struct of a third module, in a generic function",
     {"main.agc": 'import P from "pub"\n\n'
                  "def shown[T](box: P.Box[T]) -> String = box.to_row + P.Box[T].row_schema\n\n"
                  "def main() -> Void\n  puts(shown(P.Box(value: 1)))\nend\n",
      "pub.agc": 'import Orm from "orm"\n\n@Derive(Orm.row)\nstruct Box[T]\n  value: T\nend\n', "orm.agc": ORM},
     None, None, None),
    ("another module's group on a struct with private fields, in the struct's module",
     dict(other(["puts(P.shown())"], SECRET_ORM), **{"orm.agc": ORM}), None, None, None),
    ("another module's group on a struct with private fields, in a third module",
     dict(other(["puts(P.make().to_row)"], SECRET_ORM), **{"orm.agc": ORM}), "CHECK-PRIVATE-FIELD", "P.make()", None),
    ("a group of a module block imported by name",
     {"main.agc": 'import {Rows} from "blocks"\n\n@Derive(Rows.row)\nstruct Dot\n  x: Int\nend\n\n'
                  "def main() -> Void\n  puts(Dot(x: 1).to_row)\nend\n",
      "blocks.agc": 'module Rows\n  @Derivation(row)\n  def to_row[T](value: T) -> String = "r"\nend\n'},
     None, None, None),
    ("an unknown module alias in the attribute", orm(head=ORM_DOT.replace("Orm.row", "Ormm.row")),
     "CHECK-UNKNOWN-NAME", "Ormm", None),
    ("an unknown derivation of another module", orm(head=ORM_DOT.replace("Orm.row", "Orm.rows")),
     "CHECK-UNKNOWN-DERIVATION", "rows", None),
    ("a function of another module named as a derivation", orm(head=ORM_DOT.replace("Orm.row", "Orm.helper")),
     "CHECK-UNKNOWN-DERIVATION", "helper", None),
    ("a private derivation of another module in the attribute", orm(head=ORM_DOT.replace("Orm.row", "Orm.secret")),
     "CHECK-IMPORT-NAME", "secret", None),
    ("a derivation of std/derive through its alias",
     orm("puts(D.key(Dot(x: 1)))", head="@Derive(D.key)\nstruct Dot\n  x: Int\nend\n\n",
         imports='import D from "std/derive"\n\n'), "CHECK-UNKNOWN-DERIVATION", "key", None),
    ("a derivation of another module named twice", orm(head=ORM_DOT.replace("key", "Orm.row")),
     "CHECK-DUPLICATE-ATTRIBUTE", "Orm.row", (3, 18)),
    ("a derivation of another module and one of the file that give one method",
     orm(head=ORM_DOT.replace("key", "row") + '@Derivation(row)\ndef to_row[T](value: T) -> String = "r"\n\n'),
     "CHECK-DERIVE-CLASH", "row", (3, 18)),
    ("a field named like a method of a derivation of another module",
     orm(head=ORM_DOT.replace("x: Int", "to_row: Int")), "CHECK-DERIVE-CLASH", "Orm.row", None),
    ("a qualified name in @Derivation",
     orm(head='@Derivation(Orm.row)\ndef to_line[T](value: T) -> String = "l"\n\n', imports=""),
     "CHECK-DERIVATION-SHAPE",
     "Orm.row", None),
    ("a derivation with public and private functions",
     orm(lib=ORM.replace("@Derivation(secret)", "@Derivation(row)")), "CHECK-DERIVATION-SHAPE", "to_secret", None),
    ("an alias with no member in the attribute", orm(head=ORM_DOT.replace("Orm.row, key", "Orm.")),
     "PARSE-UNEXPECTED-TOKEN", ")", None),
    ("a type after the alias in the attribute", orm(head=ORM_DOT.replace("Orm.row", "Orm.Row")),
     "PARSE-UNEXPECTED-TOKEN", "Row", None),
    ("two dots in the attribute", orm(head=ORM_DOT.replace("Orm.row", "Orm.Block.row")),
     "PARSE-UNEXPECTED-TOKEN", "Block", None),
    ("a lowercase name before a dot in the attribute", orm(head=ORM_DOT.replace("Orm.row", "orm.row")),
     "PARSE-UNEXPECTED-TOKEN", ".", None),
    ("an alias split over two lines in the attribute", orm(head=ORM_DOT.replace("Orm.row", "Orm.\nrow")),
     "PARSE-UNEXPECTED-TOKEN", "row", None),
]

batch = Batch()
checked = batch.fixture()


@batch.table(
    "name, source, code, text, start", CASES, program=lambda name, source, *_: source, ids=[row[0] for row in CASES]
)
def test_derive_attribute_rule(checked, name, source, code, text, start):
    found = checked(source)
    file = "main.agc" if found is None or isinstance(source, str) else found["file"].replace("\\", "/").split("/")[-1]
    assert_rule(found, source if isinstance(source, str) else source[file], code, text)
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
    if name == "a method of a derivation of the file, not derived":
        assert "@Derive(to_yaml)" in found["help"]
    if name == "a method of a value called on the struct's name":
        assert "value.to_yaml" in found["help"]
    if name == "a derivation of the type on a value":
        assert "Dot.row_schema" in found["help"]
    if name == "an unknown module alias in the attribute":
        assert "Orm" in found["help"]
    if name == "an unknown derivation of another module":
        assert "Orm.row" in found["help"]
    if name == "a private derivation of another module in the attribute":
        assert "private" in found["help"]
    if name == "a derived method of another module's group missing from the struct":
        assert "@Derive(Orm.row)" in found["help"]
    if name == "a derived method of a group that the module cannot name":
        assert "row" not in found["help"]
    if name == "a bare name of a group of another module":
        assert "Orm.row" in found["help"]
    if name == "a private derivation of a module block":
        assert "module Orm of" in found["help"]
    if name == "a derivation of std/derive through its alias":
        assert "@Derive(key)" in found["help"]
    if name == "a field named like a method of a derivation of another module":
        assert "Orm.to_row(value)" in found["help"]
    if name == "to_map in a program with no attribute":
        assert "@Derive(to_map)" in found["help"]
    if code == "CHECK-TYPE-MISMATCH" and text is None:
        assert found["file"].endswith("derive.agc")


def golden_lines(name):
    """The lines that the VM fixture `name` prints, after asserting that they are its golden's."""
    result = run(cli() + [str(FIXTURES / "vm" / (name + ".agc"))], env=vm_environment())
    assert result.code == 0, result.stderr
    golden = json.loads((FIXTURES / "vm" / (name + ".expected")).read_text(encoding="utf-8"))
    assert result.stdout.split("\n") == golden["stdout"]
    return result.stdout.splitlines()


def test_the_golden_prints_each_method_as_its_std_derive_call():
    lines = golden_lines("derive-attribute")
    assert len(lines) == 15
    assert [line.split(" ", 1)[0] for line in lines] == ["true"] * 15
    assert [line.split(": ", 1)[1] for line in lines[10:12]] == ["the field age is missing",
                                                                 'the field age: cannot convert "old" to Int']


def test_the_golden_prints_the_methods_of_a_derivation_of_the_file():
    lines = golden_lines("derivation")
    assert lines[:4] == ["name: ann", "age: 41", "nick: ~", "true"]
    assert lines[-15:-7] == ["x,y", "true", "3", "false", "5", "6", "value", "tag name=t"]


def test_the_golden_prints_the_methods_of_derivations_of_an_imported_file_and_a_package():
    lines = golden_lines("derivation")
    assert lines[-7:] == ["color=red size=2", "2", "color,size", "red,2", "true", "value", "left,right 1,2"]


DERIVE_SOURCE = (ROOT / "stdlib" / "derive.agc").read_text(encoding="utf-8")
QUERIED = IMPORT + USER + "def main() -> Void\n  u = " + MAKE + "\n  puts(u.key)\n  puts(Derive.key(u))\nend\n"


def test_a_derived_method_is_defined_and_referenced_as_its_std_derive_function(tmp_path):
    (tmp_path / "main.agc").write_text(QUERIED, encoding="utf-8")
    found = type_at_answer(("main.agc", where(QUERIED, "u.key", 2)), cwd=tmp_path)
    assert (found["type"], found["definition"]["file"], found["definition"]["name"]) == ("String", "std/derive.agc",
                                                                                         "key")
    report = refs_answer(("main.agc", where(QUERIED, "u.key", 2)), cwd=tmp_path)
    assert places(report) == [("main.agc", *where(QUERIED, "key)"), "attribute", None),
                              ("main.agc", *where(QUERIED, "u.key", 2), "call", "main"),
                              ("main.agc", *where(QUERIED, "key(u)"), "call", "main"),
                              ("std/derive.agc", *where(DERIVE_SOURCE, "@Derivation(key)", 12), "attribute", None)]


FROM = (IMPORT + "@Derive(from_map)\nstruct User\n  name: String\nend\n\ndef main() -> Void\n"
        '  found = User.from_map({"name": "a"})\n  again: Result[User] = Derive.from_map({"name": "b"})\n'
        "  puts(found.ok? and again.ok?)\nend\n")


def test_from_map_is_defined_and_referenced_as_its_std_derive_function(tmp_path):
    (tmp_path / "main.agc").write_text(FROM, encoding="utf-8")
    found = type_at_answer(("main.agc", where(FROM, "from_map(")), cwd=tmp_path)
    assert (found["type"], found["definition"]["file"], found["definition"]["name"]) == ("Result[User]",
                                                                                         "std/derive.agc", "from_map")
    report = refs_answer(("main.agc", where(FROM, "from_map(")), cwd=tmp_path)
    assert places(report) == [("main.agc", *where(FROM, "from_map)"), "attribute", None),
                              ("main.agc", *where(FROM, "from_map("), "call", "main"),
                              ("main.agc", *where(FROM, "from_map(", 0, 2), "call", "main"),
                              ("std/derive.agc", *where(DERIVE_SOURCE, "@Derivation(from_map)", 12), "attribute",
                               None)]


SIZED = ('import Heap from "std/heap"\n\n@Derive(measure)\nstruct Box[T]\n  value: T\nend\n\n'
         "@Derivation(measure)\ndef size[T](value: T) -> Int = 1\n\n"
         "def sized[T](box: Box[T]) -> Int = box.size\n\ndef main() -> Void\n"
         "  heap = Heap.push(Heap.new do |a: Int, b: Int| a < b end, 3)\n"
         "  puts(Heap.size(heap) + sized(Box(value: 2)))\nend\n")


def test_a_derived_method_makes_templates_only_of_the_modules_that_reach_the_struct(tmp_path):
    """Heap.push reads heap.size but cannot name Box, so it stays one function; sized gets an instance."""
    (tmp_path / "main.agc").write_text(SIZED, encoding="utf-8")
    result = run(cli() + ["compile", "main.agc", "-o", "main.agcb"], cwd=tmp_path)
    assert result.code == 0, result.stderr
    compiled = (tmp_path / "main.agcb").read_bytes()
    assert b"sized[Int]" in compiled
    assert b"push[Int]" not in compiled
