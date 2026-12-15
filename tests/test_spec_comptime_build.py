"""`T.build do |field| ... end` (docs/grammar/06-semantics.md): a struct built from one value per field, through the
CLI.

The block is copied and checked once per field, with `field` standing for that field; each copy gives the field's
type or a Result of it, and the build is a Result of the struct that stops at the first error. Each case is checked
with `--json check`: a refused program gives its code and the text its span covers; message and help text are not
asserted (AGENTS.md).
"""

import json
import subprocess
import sys

from tests.agentica_test import FIXTURES, cli, run
from tests.spec_support import Batch, assert_rule

TYPES = """struct User
  name: String
  age: Int
end

struct Empty
end

struct Box[T]
  value: T
end

struct Tagged
  name: String
  nick: Optional[String]
end

struct Outer
  name: String
  inner: Tagged
end

struct Small
  n: Int8
end

enum Color
  Red
end

"""

DECODE = """def decode[T](row: Map[String, String]) -> Result[T]
  T.build do |field|
    text = row.get(field.name, "")
    comptime if field.type == Int
      text.to_i
    else
      text
    end
  end
end

"""


def program(*lines, templates=""):
    return TYPES + templates + "def main() -> Void\n" + "".join("  %s\n" % line for line in lines) + "end\n"


def build(head, *body):
    return "%s do |field|\n%s  end" % (head, "".join("    %s\n" % line for line in body))


FILLED = build("User.build", "comptime if field.type == Int", "  3", "else", '  "a"', "end")
CONN = "struct Conn\n  id: Int\n\n  private\n\n  secret: String\nend\n\ndef open() -> Conn = Conn(id: 1, secret: \"s\")\n"
LIB = DECODE


def modules(main, lib=LIB):
    return {"main.agc": 'import L from "lib"\nimport C from "conn"\n\n' + main, "lib.agc": lib, "conn.agc": CONN}


NESTED = """def nested[T](n: Int) -> Result[T]
  T.build do |field|
    comptime if field.type == String
      n.to_s
    elsif field.type == Optional[String]
      none
    else
      nested(n + 1)
    end
  end
end

"""
FIRST = ["comptime if field.type == Int", "  7", "else", '  "x"', "end"]
EMPTY = build("User.build", *FIRST, "comptime if field.type == Int", "else", "end")
COMMENT = build("User.build", *FIRST, "comptime if field.type == Int", "  # nothing", "else", "  # nothing", "end")
NESTED_EMPTY = build("User.build", *FIRST, "comptime if field.type == Int", "  comptime if field.name == \"age\"",
                     "  end", "else", "  comptime if field.name == \"name\"", "  end", "end")
UNTAKEN = build("User.build", "puts(field.name)", "comptime if field.type == Int", "  3", "end")

# (name, program, code or None, the text the span covers or None)
CASES = [
    ("a concrete struct", program("made = " + FILLED, "puts(made.unwrap!.age)"), None, None),
    ("a template bound by the expected result", program('found: Result[User] = decode({"name": "a", "age": "3"})',
                                                        "puts(found.ok?)", templates=DECODE), None, None),
    ("the build is a Result of the struct", program("made: User = " + FILLED, "puts(made.age)"),
     "CHECK-TYPE-MISMATCH", FILLED),
    ("a value of the wrong type", program("made = " + build("User.build", "3"), "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", "3"),
    ("a Result of the wrong type", program("made = " + build("User.build", '"a".to_i'), "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", '"a".to_i'),
    ("a block that ends with no value", program("made = " + build("User.build", "n = 1"), "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", "n = 1\n"),
    ("a trailing comptime if that no branch of takes the field",
     program("made = " + UNTAKEN, "puts(made.ok?)"), "CHECK-TYPE-MISMATCH",
     "comptime if field.type == Int\n      3\n    end\n"),
    ("an empty branch of a trailing comptime if", program("made = " + EMPTY, "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", "comptime if field.type == Int\n    else\n    end\n"),
    ("a branch with only a comment", program("made = " + COMMENT, "puts(made.ok?)"), "CHECK-TYPE-MISMATCH",
     "comptime if field.type == Int\n      # nothing\n    else\n      # nothing\n    end\n"),
    ("a branch with only an empty comptime if", program("made = " + NESTED_EMPTY, "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", "comptime if field.name == \"name\"\n      end\n"),
    ("a case at the end", program("made = " + build("User.build", "comptime if field.type == Int", "  case field.name",
                                                    '    "age" -> 3', "    _ -> 4", "  end", "else", '  "a"', "end"),
                                  "puts(made.ok?)"), None, None),
    ("an if with else in a trailing comptime if",
     program("made = " + build("User.build", "comptime if field.type == Int", '  if field.name == "age"',
                               '    "3".to_i', "  else", '    error("no")', "  end", "else", '  ok("a")', "end"),
             "puts(made.ok?)"), None, None),
    ("an if without else at the end", program("made = " + build("User.build", 'if field.name == "age"', "  3", "end"),
                                              "puts(made.ok?)"), "CHECK-TYPE-MISMATCH",
     'if field.name == "age"\n      3\n    end\n'),
    ("a branch of the wrong type", program("made = " + build("User.build", "comptime if field.type == Int",
                                                             "  case field.name", '    "age" -> 3', "    _ -> true",
                                                             "  end", "else", '  "a"', "end"), "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", "true"),
    ("branches that mix the field's type and a Result of it",
     program("made = " + build("User.build", "comptime if field.type == Int", '  if field.name == "age"', '    error("no")',
                               "  else", "    3", "  end", "else", '  "a"', "end"), "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", "3"),
    ("a value after a return in a branch",
     program("made = " + build("User.build", 'if field.name == "age"', '  return', "  3", "else", '  "a".size', "end"),
             "puts(made.ok?)"), "CHECK-UNREACHABLE-CODE", "3\n"),
    ("a branch that ends with return", program("made = " + build("User.build", 'if field.name == "age"', "  return",
                                                                 "else", "  3", "end"), "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", "return\n"),
    ("a comptime if at the end of a branch",
     program("made = " + build("User.build", 'if field.name == "age"', "  comptime if field.type == Int", "    3",
                               "  else", '    "a"', "  end", "else", '  "a"', "end"), "puts(made.ok?)"),
     "CHECK-TYPE-MISMATCH", 'comptime if field.type == Int\n        3\n      else\n        "a"\n      end\n'),
    ("a branch that ends with a Void call, as a copy that does", program("made = " + build("User.build", 'if field.name == "age"', '  puts("x")',
                                                               "else", "  3", "end"), "puts(made.ok?)"),
     "CHECK-VOID-VALUE", 'puts("x")'),
    ("a Result value whose item is out of range", program("made = " + build("Small.build", "ok(300)"),
                                                          "puts(made.ok?)"), "CHECK-INT-RANGE", "300"),
    ("none for an Optional field", program("made = " + build("Tagged.build", "comptime if field.name == \"nick\"",
                                                             "  none", "else", '  "a"', "end"), "puts(made.ok?)"),
     None, None),
    ("an error for a field", program("made = " + build("User.build", "comptime if field.type == Int",
                                                       '  error("no ints")', "else", '  "a"', "end"),
                                     "puts(made.ok?)"), None, None),
    ("a template that builds a nested struct by calling itself",
     program("found: Result[Outer] = nested(1)", "puts(found.ok?)", templates=NESTED), None, None),
    ("a field name that is already a local", program("field = 5", "made = " + build("User.build", "3"),
                                                     "puts(made.ok?)", "puts(field)"), "CHECK-SHADOWED-NAME", "field"),
    ("a build inside a comptime for with the same name",
     program("comptime for field in User.members", "  made = " + build("User.build", "3").replace("\n", "\n  "),
             "  puts(made.ok?)", "end"), "CHECK-SHADOWED-NAME", "field"),
    ("a generic struct named alone", program("made = " + build("Box.build", "3"), "puts(made.ok?)"),
     "CHECK-COMPTIME-STRUCT", "Box"),
    ("a template that builds another module's private struct by name",
     modules("def make[T](value: T) -> Result[C.Conn]\n  " + build("C.Conn.build", "comptime if field.type == Int",
                                                                    "  1", "else", '  "s"', "end").replace(
         "\n", "\n  ") + "\nend\n\ndef main() -> Void\n  puts(C.open().id)\n  puts(L.unused())\nend\n",
         lib="def unused() -> Int = 1\n"), "CHECK-PRIVATE-FIELD", "C.Conn.build"),
    ("a block with two parameters", program("made = User.build do |field, other|\n    3\n  end", "puts(made.ok?)"),
     "CHECK-ARITY", "User.build do |field, other|\n    3\n  end"),
    ("a struct with no fields", program("made = " + build("Empty.build", "3"), "puts(made.ok?)"),
     "CHECK-COMPTIME-STRUCT", "Empty"),
    ("an enum", program("made = " + build("Color.build", "3"), "puts(made.ok?)"), "CHECK-COMPTIME-STRUCT", "Color"),
    ("inside a block", program("made = [1].map do |n|\n    User.build do |field|\n      n\n    end\n  end",
                               "puts(made.size)"), "CHECK-COMPTIME-PLACE", None),
    ("a template bound to no struct", program('found: Result[Int] = decode({"a": "1"})', "puts(found.ok?)",
                                              templates=DECODE), "CHECK-COMPTIME-STRUCT", 'decode({"a": "1"})'),
    ("private fields of another module",
     modules("def main() -> Void\n  made = " + build("C.Conn.build", "comptime if field.type == Int", "  1", "else",
                                                    '  "s"', "end") + "\n  puts(made.ok?)\n  puts(C.open().id)\n  puts(L.unused())\nend\n",
             lib="def unused() -> Int = 1\n"), "CHECK-PRIVATE-FIELD", "C.Conn.build"),
    ("a template that builds another module's private struct",
     modules('def main() -> Void\n  found: Result[C.Conn] = L.decode({"id": "1"})\n  puts(found.ok?)\n'
             "  puts(C.open().id)\nend\n"), "CHECK-PRIVATE-FIELD", 'L.decode({"id": "1"})'),
    ("a template that builds the caller's private struct",
     modules(CONN.replace("Conn", "Mine").replace("def open", "def mine") + "\ndef main() -> Void\n"
             '  found: Result[Mine] = L.decode({"id": "1"})\n  puts(found.ok?)\n  puts(C.open().id)\n'
             "  puts(mine().id)\nend\n"), None, None),
]

batch = Batch()
checked = batch.fixture()


@batch.table("name, source, code, text", CASES, program=lambda name, source, *_: source)
def test_build_rule(checked, name, source, code, text):
    found = checked(source)
    assert_rule(found, source if isinstance(source, str) else source["main.agc"], code, text)


RUN = TYPES + """struct Point
  x: Int
  y: Int
end

""" + DECODE + """def main() -> Void
  found: Result[User] = decode({"name": "Ana", "age": "41"})
  user = found.unwrap!
  puts("#{user.name} #{user.age}")
  late: Result[User] = decode({"name": "Bo", "age": "x"})
  puts(late.ok?)
  point: Result[Point] = decode({"x": "1", "y": "2"})
  puts(point.unwrap!.y)
  plain = User.build do |field|
    comptime if field.type == Int
      7
    else
      field.name
    end
  end
  puts(plain.unwrap!.name)
end
"""


def test_a_build_runs_each_copy_and_stops_at_the_first_error(tmp_path):
    path = tmp_path / "main.agc"
    path.write_text(RUN, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, "Ana 41\nfalse\n2\nname\n"), result.stderr


def test_the_decode_golden_matches_its_python_peer():
    golden = FIXTURES / "vm" / "comptime-build.agc"
    result = run(cli() + [str(golden)])
    assert result.code == 0, result.stderr
    peer = subprocess.run([sys.executable, "-I", str(FIXTURES / "comptime-build-peer.py")], capture_output=True,
                          text=True, check=True)
    assert result.stdout == peer.stdout
    golden = json.loads((FIXTURES / "vm" / "comptime-build.expected").read_text(encoding="utf-8"))
    assert result.stdout.split("\n") == golden["stdout"]
