"""`comptime for field in Type.members` (docs/grammar/06-semantics.md), through the CLI.

Each case is checked with `--json check`: a refused program gives its code and the text its span covers; message and
help text are not asserted (AGENTS.md). The body is copied and checked once per field of the struct, with the loop
name standing for that field: `field.name` is its name and `value[field]` its value.
"""
import json

import pytest

from tests.agentica_test import cli, run
from tests.spec_support import Batch, assert_rule

TYPES = """struct User
  name: String
  age: Int
end

struct Point
  x: Int
end

struct Box[T]
  label: String
  value: T
end

enum Color
  Red
end

type Alias = User

struct Empty
end

struct Bag[T]
  items: List[T]
end

"""


def program(*lines):
    return TYPES + "def main() -> Void\n  user = User(name: \"Ana\", age: 3)\n" + "".join(
        "  %s\n" % line for line in lines) + "  puts(user.age)\nend\n"


def loop(*body, head="User.members", name="field"):
    return ["comptime for %s in %s" % (name, head), *("  " + line for line in body), "end"]


PRIVATE_LIB = "struct Conn\n  id: Int\n\n  private\n\n  secret: String\nend\n\ndef open() -> Conn = Conn(id: 1, secret: \"s\")\n"

# (name, program, code or None, the text the span covers or None)
CASES = [
    ("name and value of each field", program(*loop('puts("#{field.name}=#{user[field]}")')), None, None),
    ("a field's type in a copy", program(*loop("text: String = user[field]")), "CHECK-TYPE-MISMATCH",
     "user[field]"),
    ("a generic struct", program('box = Box(label: "b", value: 1)', *loop("puts(box[field].to_s)", head="Box.members")),
     None, None),
    ("nested loops", program(*loop(*loop("puts(field.name + other.name)", head="Point.members", name="other"))),
     None, None),
    ("inside if and while", program("n = 0", "while n < 1", "  n += 1", "  if n > 0",
                                    *("    " + line for line in loop("puts(field.name)")), "  end", "end"), None, None),
    ("an enum", program(*loop("puts(1)", head="Color.members")), "CHECK-COMPTIME-ITERABLE", "Color.members"),
    ("a type alias", program(*loop("puts(1)", head="Alias.members")), "CHECK-COMPTIME-ITERABLE", "Alias.members"),
    ("a list value", program(*loop("puts(1)", head="[1, 2]")), "CHECK-COMPTIME-ITERABLE", "[1, 2]"),
    ("a list of members", program(*loop("puts(1)", head="User.members.reverse")), "CHECK-COMPTIME-ITERABLE",
     "User.members.reverse"),
    ("the field as a value", program(*loop("puts(field)")), "CHECK-COMPTIME-FIELD", "field"),
    ("the field assigned", program(*loop("f = field", "puts(f.name)")), "CHECK-COMPTIME-FIELD", "field"),
    ("the field's type outside a condition", program(*loop("puts(field.type)")), "CHECK-COMPTIME-FIELD",
     "field.type"),
    ("another member of the field", program(*loop("puts(field.size)")), "CHECK-COMPTIME-FIELD", "field.size"),
    ("a method call on the field", program(*loop("puts(field.name())")), "CHECK-COMPTIME-FIELD", "field"),
    ("a value of another struct", program("p = Point(x: 1)", *loop("puts(p[field].to_s)")), "CHECK-TYPE-MISMATCH",
     "p"),
    ("break straight in the body", program("while true", *("  " + line for line in loop("break")), "end"),
     "CHECK-COMPTIME-PLACE", "break"),
    ("next in a loop of the body", program(*loop("for n in [1]", "  next if n > 0", "  puts(n)", "end")), None, None),
    ("in a block", program("[1].each do |n|", *("  " + line for line in loop("puts(n)")), "end"),
     "CHECK-COMPTIME-PLACE", "\n".join(["comptime for field in User.members", "      puts(n)", "    end", ""])),
    ("the loop name is visible", program("field = 1", *loop("puts(1)"), "puts(field)"), "CHECK-SHADOWED-NAME",
     "field"),
    ("the same name nested", program(*loop(*loop("puts(1)"))), "CHECK-SHADOWED-NAME", "field"),
    ("a binding takes the loop name", program(*loop("field = 2", "puts(field)")), "CHECK-SHADOWED-NAME",
     "field = 2\n"),
    ("a block parameter takes the loop name", program(*loop("[1].each do |field| puts(field) end")),
     "CHECK-SHADOWED-NAME", "field"),
    ("a pattern takes the loop name", program(*loop("case some(1)", "  some(field) -> puts(field)", "  none -> puts(0)",
                                                    "end")), "CHECK-SHADOWED-NAME", "some(field)"),
    ("a struct with no fields", program(*loop("puts(1)", head="Empty.members")), "CHECK-COMPTIME-ITERABLE",
     "Empty.members"),
    ("a nested copy", program(*loop(*loop("n: Int = field.name", head="Point.members", name="other"))),
     "CHECK-TYPE-MISMATCH", "field.name"),
    ("comptime is a reserved word", program("comptime = 1"), "PARSE-RESERVED-WORD", "comptime"),
    ("comptime before while", program("comptime while true", "end"), "PARSE-COMPTIME-FORM", "comptime"),
    ("comptime at the top level", TYPES + "comptime for field in User.members\nend\n", "PARSE-TOP-LEVEL-STATEMENT",
     "comptime"),
    ("private fields of another module",
     {"main.agc": 'import L from "lib"\n\ndef main() -> Void\n  c = L.open()\n  comptime for f in L.Conn.members\n'
      "    puts(c[f])\n  end\nend\n", "lib.agc": PRIVATE_LIB}, "CHECK-PRIVATE-FIELD", "L.Conn"),
    ("private fields in their module",
     PRIVATE_LIB + "\ndef main() -> Void\n  c = open()\n  comptime for f in Conn.members\n    puts(c[f])\n  end\nend\n",
     None, None),
]


def when(condition, *body, otherwise=()):
    rows = ["comptime if " + condition, *("  " + line for line in body)]
    if otherwise:
        rows += ["else", *("  " + line for line in otherwise)]
    return rows + ["end"]


TYPED = 'puts("#{field.name} #{user[field] + 1}")'
CASES += [
    ("a comptime if picks a branch per field", program(*loop(*when("field.type == Int", TYPED, otherwise=[
        'puts(user[field] + "!")']))), None, None),
    ("the branch not taken is not checked", program(*loop(*when("field.type == Bool", "n: Int = true"))), None,
     None),
    ("the branch taken is checked", program(*loop(*when("field.name != \"name\"", "s: String = user[field]",
                                                         "puts(s)"))), "CHECK-TYPE-MISMATCH", "user[field]"),
    ("elsif, not, and, or", program(*loop("comptime if field.type == String and field.name == \"age\"", "  puts(1)",
                                          "elsif !(field.type != Int) or field.type.list?", "  puts(user[field] + 1)",
                                          "else", '  puts(user[field] + "!")', "end")), None, None),
    ("a run-time condition", program(*loop(*when("user.age > 1", "puts(1)"))), "CHECK-COMPTIME-CONDITION",
     "user.age > 1"),
    ("a comptime if outside a comptime for", program(*when("user.age == 3", "puts(1)")), "CHECK-COMPTIME-CONDITION",
     "user.age == 3"),
    ("a type compared with a text", program(*loop(*when("field.type == \"Int\"", "puts(1)"))),
     "CHECK-COMPTIME-CONDITION", "field.type == \"Int\""),
    ("a name compared with a type", program(*loop(*when("field.name == Int", "puts(1)"))), "CHECK-COMPTIME-CONDITION",
     "field.name == Int"),
    ("one wrong side of an or", program(*loop(*when("field.type == Int or user.age > 1", "puts(1)"))),
     "CHECK-COMPTIME-CONDITION", "field.type == Int or user.age > 1"),
    ("another type test", program(*loop(*when("field.type.map?", "puts(1)"))), "CHECK-COMPTIME-CONDITION",
     "field.type.map?"),
    ("an unknown type", program(*loop(*when("field.type == Intt", "puts(1)"))), "CHECK-UNKNOWN-TYPE", "Intt"),
    ("a field typed by a type parameter", program('box = Box(label: "b", value: 1)', *loop(
        *when("field.type == Int", "puts(1)"), head="Box.members")), "CHECK-COMPTIME-CONDITION", "field.type == Int"),
    ("the name of a field typed by a type parameter", program('box = Box(label: "b", value: 1)', *loop(
        *when("field.name == \"value\"", "puts(box[field] + 1)"), head="Box.members")), None, None),
    ("a comptime if in a block", program(*loop("[1].each do |n|", *("  " + line for line in when(
        "field.type == Int", "puts(n)")), "end")), "CHECK-COMPTIME-PLACE",
     "\n".join(["comptime if field.type == Int", "        puts(n)", "      end", ""])),
    ("break in a comptime if", program(*loop(*when("field.type == Int", "break"))), "CHECK-COMPTIME-PLACE", "break"),
    ("a type parameter of the function", TYPES + "def pick[T](user: User, probe: T) -> Void\n" + "".join(
        "  %s\n" % line for line in loop(*when("field.type == T", "puts(1)"))) + "end\n\ndef main() -> Void\n"
     "  pick(User(name: \"a\", age: 1), 5)\nend\n", "CHECK-COMPTIME-CONDITION", "field.type == T"),
    ("a list of a type parameter of the function", TYPES + "def pick[T](user: User, probe: T) -> Void\n" + "".join(
        "  %s\n" % line for line in loop(*when("field.type != List[T]", "puts(1)"))) + "end\n\ndef main() -> Void\n"
     "  pick(User(name: \"a\", age: 1), 5)\nend\n", "CHECK-COMPTIME-CONDITION", "field.type != List[T]"),
    ("a name that no field has", program(*loop(*when("field.name == \"agee\"", "puts(1)"))),
     "CHECK-COMPTIME-CONDITION", "field.name == \"agee\""),
    ("a type test on a list of a type parameter", program('bag = Bag(items: [1])', *loop(
        *when("field.type.list?", "puts(bag[field].size)"), head="Bag.members")), None, None),
    ("a plain if on the field's type", program(*loop("if field.type == Int", "  puts(1)", "end")),
     "CHECK-COMPTIME-FIELD", "field.type"),
    ("comptime before elsif", program(*loop("if true", "  puts(1)", "comptime elsif true", "  puts(2)", "end")),
     "PARSE-COMPTIME-FORM", "comptime"),
]

batch = Batch()
checked = batch.fixture()


@batch.table("name, source, code, text", CASES, program=lambda name, source, *_: source)
def test_comptime_for_rule(checked, name, source, code, text):
    found = checked(source)
    assert_rule(found, source if isinstance(source, str) else source["main.agc"], code, text)


def test_a_problem_in_a_copy_names_the_field_of_that_copy(checked):
    source = program(*loop("text: String = user[field]"))
    lines = source.split("\n")
    head = next(at for at, line in enumerate(lines) if "comptime for" in line)
    found = checked(source)
    assert [(label["range"]["start"]["line"], label["range"]["start"]["column"]) for label in found["labels"]] == [
        (head + 1, lines[head].index("User.members") + 1)]
    assert '"age"' in found["labels"][0]["text"]


def test_the_copies_run_once_per_field_in_declaration_order(tmp_path):
    path = tmp_path / "main.agc"
    path.write_text(program(*loop('puts("#{field.name}=#{user[field]}")')), encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, "name=Ana\nage=3\n3\n")


def arm(*body):
    return ["case user.age", "  3 ->", *("    " + line for line in body), "  _ -> 0", "end"]


def in_case(start, *body):
    rows = arm(*body)
    return [start + rows[0], *rows[1:]]


# A case that gives a value holds statements, so a copy can sit inside an expression: each place the parser puts one.
PLACES = [
    ("a compound assignment", ["n = 0", *in_case("n += ", *loop("puts(field.name)"), "1"), "puts(n)"], "name\nage\n1\n"),
    ("a binding", in_case("n = ", *loop("puts(field.name)"), "2") + ["puts(n)"], "name\nage\n2\n"),
    ("a typed binding", in_case("n: Int = ", *loop("puts(user[field].to_s)"), "4") + ["puts(n)"], "Ana\n3\n4\n"),
    ("a case statement", ["case user.age", "  3 ->", *("    " + line for line in loop("puts(field.name)")),
                          "  _ -> puts(0)", "end"], "name\nage\n"),
    ("a case in an arm of a case", in_case("n = ", *in_case("m = ", *loop("puts(field.name)"), "5"), "m") + ["puts(n)"],
     "name\nage\n5\n"),
]


@pytest.mark.parametrize("name,lines,stdout", PLACES, ids=[place[0] for place in PLACES])
def test_a_copy_inside_a_case_value_runs(tmp_path, name, lines, stdout):
    path = tmp_path / "main.agc"
    path.write_text(program(*lines), encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, stdout + "3\n"), result.stdout + result.stderr


def test_a_copy_inside_a_case_value_returned_runs(tmp_path):
    source = TYPES + "def count(user: User) -> Int\n" + "".join("  %s\n" % line for line in in_case(
        "return ", *loop("puts(field.name)"), "7")) + "end\n\ndef main() -> Void\n  puts(count(User(name: \"a\", age: 3)).to_s)\nend\n"
    path = tmp_path / "main.agc"
    path.write_text(source, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, "name\nage\n7\n"), result.stdout + result.stderr


ROW = """struct Row
  id: Int
  user: User
  tags: List[String]
  note: Optional[String]
end

"""


def test_a_comptime_if_runs_the_branch_of_each_field(tmp_path):
    shown = ["comptime if field.type.struct?", '  puts("#{field.name} struct")',
             "elsif field.type.list? or field.type.optional?", '  puts("#{field.name} many")',
             "elsif field.name == \"id\"", '  puts("#{field.name} #{row[field] + 1}")', "end"]
    source = ROW + program('row = Row(id: 1, user: user, tags: [], note: none)', *loop(*shown, head="Row.members"))
    path = tmp_path / "main.agc"
    path.write_text(source, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, "id 2\nuser struct\ntags many\nnote many\n3\n"), result.stderr


def test_a_comptime_if_in_a_case_value_runs(tmp_path):
    body = loop(*when("field.type == Int", "puts(user[field] + 1)", otherwise=["puts(field.name)"]))
    path = tmp_path / "main.agc"
    path.write_text(program(*in_case("n = ", *body, "4"), "puts(n)"), encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, "name\n4\n4\n3\n"), result.stdout + result.stderr


BODIES = """import Analysis from "std/analysis"

def main() -> Void
  session = Analysis.open(Analysis.workspace())
  case Analysis.bodies(session, %s)
    ok(found) -> puts(Analysis.bodies_json(found).to_s)
    error(e) -> puts("error #{e}")
  end
end
"""


def type_nodes(node):
    found = [node] if node["kind"] == "type" else []
    for child in node["children"]:
        found += type_nodes(child)
    return found


def main_body(tmp_path, loop_body):
    """The Analysis.bodies nodes of main, which loops over the fields of P with `loop_body`."""
    target = tmp_path / "p.agc"
    target.write_text("struct P\n  x: Int\n  y: String\nend\n\ndef main() -> Void\n  p = P(x: 1, y: \"a\")\n"
                      "  comptime for f in P.members\n" + loop_body + "  end\nend\n", encoding="utf-8")
    driver = tmp_path / "bodies.agc"
    driver.write_text(BODIES % json.dumps(str(target)), encoding="utf-8")
    result = run(cli() + [str(driver)])
    assert result.code == 0, result.stderr
    return json.loads(result.stdout)["functions"][0]["body"]


def test_the_copies_take_ids_past_the_receiver_of_the_head_in_a_program_without_constants(tmp_path):
    # The linker gives the type name of `P.members` an id past the parser's ids; the copies must not reuse it.
    body = main_body(tmp_path, "    v = p[f]\n    puts(v.to_s)\n")
    heads = [found for node in body for found in type_nodes(node)]
    assert [(head["text"], head["type"]["kind"]) for head in heads] == [("P", "none")]


def kinds(node):
    return [(node["kind"], node["text"], node["type"]["kind"])] + [found for child in node["children"]
                                                                   for found in kinds(child)]


def test_analysis_marks_a_comptime_if_and_types_only_the_branch_of_the_first_field(tmp_path):
    body = main_body(tmp_path, "    comptime if f.type == Int\n      a = p[f] + 1\n      puts(a.to_s)\n    else\n"
                     "      b = p[f]\n      puts(b)\n    end\n")
    found = [row for node in body for row in kinds(node)]
    assert ("comptime-if", "", "none") in found
    assert [(kind, text, type) for kind, text, type in found if kind == "let"] == [
        ("let", "p", "struct"), ("let", "a", "builtin"), ("let", "b", "none")]


def test_a_problem_in_a_nested_copy_names_the_field_of_each_loop(checked):
    source = program(*loop(*loop("n: Int = field.name", head="Point.members", name="other")))
    found = checked(source)
    assert found["code"] == "CHECK-TYPE-MISMATCH"
    assert [label["text"].split('"')[1] for label in found["labels"]] == ["x", "name"]


def test_a_comptime_loop_runs_in_the_repl(tmp_path):
    entries = TYPES + 'def show(user: User) -> Void\n  comptime for f in User.members\n    puts("#{f.name}=#{user[f]}")\n' \
        '  end\nend\n\nshow(User(name: "a", age: 1))\nshow(User(name: "b", age: 2))\n'
    result = run(cli() + ["repl"], stdin=entries, cwd=tmp_path)
    assert result.code == 0, result.stderr
    assert result.stdout.splitlines()[-4:] == ["name=a", "age=1", "name=b", "age=2"]


def test_a_copy_inside_a_compound_assignment_runs_in_the_repl(tmp_path):
    entries = TYPES + "def count(user: User) -> Int\n  n = 0\n  n += case user.age\n    1 ->\n" \
        "      comptime for f in User.members\n        puts(f.name)\n      end\n      1\n    _ -> 2\n  end\n  n\nend\n\n" \
        "count(User(name: \"a\", age: 1))\n"
    result = run(cli() + ["repl"], stdin=entries, cwd=tmp_path)
    assert result.code == 0, result.stderr
    assert result.stdout.splitlines()[-3:] == ["name", "age", "=> 1 : Int"]
