"""Templates (docs/grammar/06-semantics.md): a generic function with comptime forms is checked once for any type, and
its comptime forms once per list of types its calls bind, through the CLI.

Each case is checked with `--json check`: a refused program gives its code and the text its span covers; message and
help text are not asserted (AGENTS.md).
"""

import json
from pathlib import PureWindowsPath

from tests.agentica_test import cli, run
from tests.spec_support import Batch, analysis_bodies, assert_rule, check_paths, covered, main_of

TYPES = """struct User
  name: String
  age: Int
end

struct Box[T]
  label: String
  value: T
end

struct Empty
end

"""

CELLS = """def cells[T](value: T) -> List[String]
  out: List[String] = []
  comptime for field in T.members
    out = out.push("#{field.name}=#{value[field]}")
  end

  out
end

"""


def program(*lines, templates=CELLS):
    return TYPES + templates + "def main() -> Void\n  user = User(name: \"Ana\", age: 3)\n" + "".join(
        "  %s\n" % line for line in lines) + "  puts(user.age)\nend\n"


def template(head, *body, last="1"):
    return "def %s\n  comptime for field in T.members\n%s  end\n\n  %s\nend\n\n" % (
        head, "".join("    %s\n" % line for line in body), last)


PICK = template("pick[T, U](value: T, probe: U) -> Int", "comptime if field.type == U", '  puts(field.name)', "end")
LISTED = template("pick[T, U](value: T, probe: U) -> Int", "comptime if field.type == List[U]", "  puts(1)", "end")
OPTIONAL = template("pick[T, U](value: T, probe: U) -> Int", "comptime if field.type != Optional[U]", "  puts(1)", "end")
BROKEN = template("broken[T](value: T) -> Int", "n: Int = value[field]")
NAMES = template("names[T]() -> Optional[T]", "puts(field.name)", last="none")
COUNT = template("count[T](values: List[T]) -> Int", "puts(field.name)", last="values.size")
DEEP = template("deep[T](value: T, n: Int) -> Int", "puts(field.name)",
                last="return 0 if n == 0\n\n  deep(Box(label: \"x\", value: value), n - 1)")
WIDE = "struct Two[A, B]\n  a: A\n  b: B\nend\n\n" + template(
    "wide[T](value: T, n: Int) -> Int", "puts(field.name)",
    last="return 0 if n == 0\n\n  wide(Two(a: value, b: value), n - 1)").replace("T.members", "User.members")
SPREAD = template("spread[T](value: T, n: Int) -> Int", "puts(field.name)",
                  last="return 0 if n == 0\n\n  spread(some(value), n - 1) + spread([value], n - 1)").replace(
                      "T.members", "User.members")
AGE = template("older[T](value: T) -> Int", "puts(value[field])", last="value.age + 1")
LIB = CELLS + template("tag[T, U](handle: T, value: U) -> Int", "puts(value[field])", last="0").replace(
    "T.members", "U.members")
DEEP_LIB = """struct Box[T]
  value: T
end

def inner[T](x: T) -> String
  out: List[String] = []
  comptime for field in T.members
    out = out.push(deep(x[field]))
  end
  out.join(" ")
end

def deep[U](y: U) -> String
  out: List[String] = []
  comptime for field in U.members
    out = out.push("#{field.name}=#{y[field]}")
  end
  out.join(" ")
end

def via[T](x: T) -> String = inner(x)
def via2[T](x: T) -> String = via(x)
"""
JSON_LIB = """struct Row
  id: Int
end

def enc[T](value: T) -> String
  comptime for field in Row.members
    puts(field.name)
  end

  JSON.encode(value)
end

def tree[T](value: T) -> JSON.Value
  comptime for field in Row.members
    puts(field.name)
  end

  JSON.from(value)
end
"""
OWN_LIB = """struct Secret
  id: Int

  private

  pin: String
end

""" + CELLS + """def tagged[T](value: T) -> List[String]
  comptime for field in T.members
    puts(field.name)
  end

  cells(Secret(id: 1, pin: "p"))
end
"""
TICK = "struct Tick\n  n: Int\nend\n\n"


def inside(call):
    """A template `hand[T](value: T)` that makes `call` of `value` in the body of a comptime for over Tick."""
    return TICK + "def hand[T](value: T) -> String\n  out = \"\"\n  comptime for field in Tick.members\n" \
        "    out = %s.to_s\n  end\n\n  out\nend\n" % call


def outside(call):
    """The template of inside(call) with the call after the comptime for."""
    return TICK + "def hand[T](value: T) -> String\n  out = \"\"\n  comptime for field in Tick.members\n" \
        "    puts(field.name)\n  end\n\n  out = %s.to_s\n  out\nend\n" % call


FOUND = template("found[U]() -> Optional[U]", "puts(field.name)", last="none").replace("T.members", "U.members")


def reached(body, head="hand[T](value: T) -> String", last="out"):
    """A template `hand` whose comptime for over Tick reaches T through `body`, not through a name it reads."""
    return TICK + FOUND + "def %s\n  out = \"\"\n  comptime for field in Tick.members\n%s  end\n\n  %s\nend\n" % (
        head, "".join("    %s\n" % line for line in body), last)


OWN = 'Mine(name: C.open().id.to_s, key: "k")'
REACHED = [
    ("a local assigned from a template", reached(["got: Optional[T] = found()", "out = got.none?.to_s"])),
    ("a lambda of T", reached(["_f = ->(x: T) { JSON.encode(x) }", "out = field.name"])),
    ("an annotated empty list", reached(["empty: List[T] = []", "out = JSON.encode(empty)"])),
    ("a return", reached(["return found()"], "hand[T](value: T) -> Optional[T]", "none").replace(
        '  out = ""\n', "")),
    ("an outer local set from a template", reached(["out = found()"], last="out.none?.to_s").replace(
        '  out = ""\n', "  out: Optional[T] = none\n")),
]


def handed(lib, call="C.open()", mine=""):
    """A main that passes `call` to the template `hand` of `lib`, which may call the templates of DEEP_LIB as D."""
    return {"main.agc": 'import L from "lib"\nimport C from "conn"\n\n%sdef main() -> Void\n  puts(L.hand(%s))\nend\n'
            % (mine, call), "lib.agc": 'import D from "deep"\n\n' + lib if "D." in lib else lib,
            "deep.agc": DEEP_LIB, "conn.agc": CONN}


CONN = "struct Conn\n  id: Int\n\n  private\n\n  secret: String\nend\n\ndef open() -> Conn = Conn(id: 1, secret: \"s\")\n"



def uses(lib, call, mine=""):
    """A main that imports `lib` as L and the module of CONN as C, declares `mine` and puts `call`."""
    return {"main.agc": 'import L from "lib"\nimport C from "conn"\n\n%sdef main() -> Void\n  puts(%s)\nend\n' % (
        mine, call), "lib.agc": lib, "conn.agc": CONN}


MINE = "struct Mine\n  name: String\n\n  private\n\n  key: String\nend\n\n"
CODEC = """@Derivation(json_text)
def from_json[T](text: String) -> Result[T] = T.codec.decode(text)

@Derivation(json_text)
def schema_of[T](value: T) -> String = JSON.schema(T).to_s

@Derivation(json_text)
def twice[T](text: String) -> Result[T] = from_json(text)

def encoded[T](value: T) -> String
  comptime for field in T.members
    puts(field.name)
  end

  T.codec.encode(value)
end

"""
DECODE_T = 'JSON.decode("{}", T).ok?.to_s + T.codec.encode(value)'
PLAIN = "def plain[T](value: T) -> String\n  %s\nend\n\n"


def decoding(*lines):
    """A program with the templates of CODEC whose main runs `lines`."""
    return TYPES + "struct Handle\n  run: Fn[Int, Int]\nend\n\n" + CODEC + "def main() -> Void\n" + "".join(
        "  %s\n" % line for line in lines) + "end\n"


# (name, program, code or None, the text the span covers or None)
CASES = [
    ("a template per struct", program("puts(cells(user))", 'puts(cells(Box(label: "b", value: 1)))'), None, None),
    ("a value that is no struct", program("puts(cells(5))"), "CHECK-COMPTIME-STRUCT", "5"),
    ("a list of structs", program("puts(cells([user]))"), "CHECK-COMPTIME-STRUCT", "[user]"),
    ("a struct with no fields", program("puts(cells(Empty()))"), "CHECK-COMPTIME-STRUCT", "Empty()"),
    ("bound inside an argument", program("puts(count([1]))", templates=COUNT), "CHECK-COMPTIME-STRUCT", "[1]"),
    ("bound by the expected result", program("found: Optional[User] = names()", "puts(found.none?)",
                                             templates=NAMES), None, None),
    ("bound to no struct by the expected result", program("found: Optional[Int] = names()", "puts(found.none?)",
                                                          templates=NAMES), "CHECK-COMPTIME-STRUCT", "names()"),
    ("a bound type parameter on the type side", program("puts(pick(user, 1))", templates=PICK), None, None),
    ("a list of a bound type parameter", program("puts(pick(user, 1))", templates=LISTED), None, None),
    ("an Optional of a bound type parameter", program("puts(pick(user, 1))", templates=OPTIONAL), None, None),
    ("a struct parameter bound with the template's", program('puts(pick(Box(label: "b", value: 1), 1))',
                                                             templates=PICK), None, None),
    ("a head that names no type parameter", program("puts(cells(user))", templates=CELLS.replace("T.members",
                                                                                                    "Q.members")),
     "CHECK-COMPTIME-ITERABLE", "Q.members"),
    ("a problem in an instance", program("puts(broken(user))", templates=BROKEN), "CHECK-TYPE-MISMATCH",
     "value[field]"),
    ("comptime forms of a template nobody calls", program(templates=BROKEN), None, None),
    ("an operation on T outside the comptime forms", program("puts(older(user))", templates=AGE),
     "CHECK-UNKNOWN-METHOD", "value.age"),
    ("a problem outside the comptime forms of a template nobody calls",
     program(templates=BROKEN.replace("\n  1\n", '\n  1 + ""\n')), "CHECK-TYPE-MISMATCH", "+"),
    ("types that nest without end", program("puts(deep(user, 2))", templates=DEEP), "CHECK-EXPANSION-LIMIT",
     'deep(Box(label: "x", value: value), n - 1)'),
    ("types that grow wider without end", program("puts(wide(1, 40))", templates=WIDE), "CHECK-EXPANSION-LIMIT",
     "wide(Two(a: value, b: value), n - 1)"),
    ("more instances than the budget", program("puts(spread(1, 20))", templates=SPREAD), "CHECK-EXPANSION-LIMIT",
     "main"),
    ("a reference to a template", program("f: Fn[User, List[String]] = &cells", "puts(f.call(user))"), None, None),
    ("a template that calls a template", program("puts(both(user))", templates=CELLS + "def both[T](value: T) -> "
                                                 "List[String] = cells(value).concat(cells(value))\n\n"), None, None),
    ("private fields of a struct bound to a parameter the template never loops over",
     {"main.agc": 'import L from "lib"\nimport C from "conn"\n\nstruct Row\n  id: Int\nend\n\ndef main() -> Void\n'
                  '  puts(L.tag(C.open(), Row(id: 1)))\nend\n', "lib.agc": LIB, "conn.agc": CONN},
     "CHECK-PRIVATE-FIELD", "C.open()"),
    ("private fields reached through generic functions and a generic struct",
     uses(DEEP_LIB, "L.via2(L.Box(value: C.open()))"), "CHECK-PRIVATE-FIELD", "L.Box(value: C.open())"),
    ("JSON.encode in a template of another module's private struct", uses(JSON_LIB, "L.enc(C.open())"),
     "CHECK-PRIVATE-FIELD", "C.open()"),
    ("JSON.from in a template of another module's private struct", uses(JSON_LIB, "L.tree(C.open())"),
     "CHECK-PRIVATE-FIELD", "C.open()"),
    ("JSON.encode in a template of the caller's private struct",
     uses(JSON_LIB, 'L.enc(Mine(name: C.open().id.to_s, key: "k"))', MINE), None, None),
    ("JSON.from in a template of the caller's private struct",
     uses(JSON_LIB, 'L.tree(Mine(name: C.open().id.to_s, key: "k"))', MINE), None, None),
    ("a template that loops over its own module's private struct for another module",
     uses(OWN_LIB, "L.tagged(Row(a: C.open().id))", "struct Row\n  a: Int\nend\n\n"),
     None, None),
    ("a template called inside a comptime body", handed(inside("D.deep(value)")), "CHECK-PRIVATE-FIELD",
     "C.open()"),
    ("a template called after a comptime body", handed(outside("D.deep(value)")), "CHECK-PRIVATE-FIELD",
     "C.open()"),
    ("generic functions called inside a comptime body", handed(inside("D.via2(value)")), "CHECK-PRIVATE-FIELD",
     "C.open()"),
    ("JSON.encode inside a comptime body of another module's private struct", handed(inside("JSON.encode(value)")),
     "CHECK-PRIVATE-FIELD", "C.open()"),
    ("JSON.encode after a comptime body of another module's private struct", handed(outside("JSON.encode(value)")),
     "CHECK-PRIVATE-FIELD", "C.open()"),
    ("JSON.encode inside a comptime body of the caller's private struct",
     handed(inside("JSON.encode(value)"), 'Mine(name: C.open().id.to_s, key: "k")', MINE), None, None),
    ("JSON.from inside a comptime body of the caller's private struct",
     handed(inside("JSON.from(value)"), 'Mine(name: C.open().id.to_s, key: "k")', MINE), None, None),
    *[("T reached in a comptime body through " + name + ", the caller's own struct", handed(lib, OWN, MINE), None,
       None) for name, lib in REACHED],
    ("T reached in a comptime body through a local, another module's struct", handed(REACHED[0][1]),
     "CHECK-PRIVATE-FIELD", "C.open()"),
    ("private fields bound in their module",
     {"main.agc": 'import L from "lib"\n\n' + CONN + "\ndef main() -> Void\n  puts(L.cells(open()))\nend\n",
      "lib.agc": LIB}, None, None),
    ("a template in a module block", TYPES + "module Rows\n" + "".join("  %s\n" % line if line else "\n" for line in
                                                                        CELLS.rstrip("\n").split("\n")) + "end\n\n"
     "def main() -> Void\n  puts(Rows.cells(User(name: \"a\", age: 1)))\nend\n", None, None),
    ("T.codec and JSON.schema(T) bound to a struct", decoding('found: Result[User] = from_json("{}")', "puts(found)",
                                                              'puts(schema_of(User(name: "a", age: 1)))'), None, None),
    ("T.codec bound to a generic struct", decoding('box: Result[Box[Int]] = from_json("{}")', "puts(box)",
                                                   'puts(schema_of(Box(label: "b", value: 1)))'), None, None),
    ("T.codec bound to a type that is not decodable", decoding('found: Result[Int] = from_json("1")', "puts(found)"),
     "CHECK-NOT-DECODABLE", "T"),
    ("T.codec bound to a list", decoding('found: Result[List[Int]] = from_json("[1]")', "puts(found)"),
     "CHECK-TYPE-MISMATCH", "T"),
    ("JSON.schema(T) bound to a struct that is not decodable",
     decoding("puts(schema_of(Handle(run: ->(x: Int) { x })))"), "CHECK-NOT-DECODABLE", "T"),
    ("JSON.decode with T in a template", decoding().replace("JSON.schema(T).to_s", DECODE_T),
     "CHECK-NOT-DECODABLE", "T"),
    ("T.codec in a generic function that is no template", TYPES + PLAIN % "T.codec.encode(value)" + main_of(
        'puts(plain(User(name: "a", age: 1)))'), "CHECK-UNKNOWN-NAME", "T.codec"),
    ("JSON.schema(T) in a generic function that is no template", TYPES + PLAIN % "JSON.schema(T).to_s" + main_of(
        'puts(plain(User(name: "a", age: 1)))'), "CHECK-NOT-DECODABLE", "T"),
    ("T.codec of another module's private struct", uses(CODEC, "L.encoded(C.open())"), "CHECK-PRIVATE-FIELD",
     "C.open()"),
    ("JSON.schema(T) of another module's private struct", uses(CODEC, "L.schema_of(C.open())"),
     "CHECK-PRIVATE-FIELD", "C.open()"),
    ("T.codec of a derivation that forges another module's private struct",
     uses(CODEC, 'forge().ok?', "def forge() -> Result[C.Conn] = L.from_json(\"{}\")\n\n"),
     "CHECK-PRIVATE-FIELD", 'L.from_json("{}")'),
    ("a derivation that forges another module's private struct through a derivation it calls",
     uses(CODEC, 'forge().ok?', "def forge() -> Result[C.Conn] = L.twice(\"{}\")\n\n"),
     "CHECK-PRIVATE-FIELD", 'L.twice("{}")'),
    ("T.codec of the caller's private struct",
     uses(CODEC, 'L.encoded(Mine(name: C.open().id.to_s, key: "k"))', MINE), None, None),
]

batch = Batch()
checked = batch.fixture()


@batch.table("name, source, code, text", CASES, program=lambda name, source, *_: source)
def test_template_rule(checked, name, source, code, text):
    found = checked(source)
    assert_rule(found, source if isinstance(source, str) else source["main.agc"], code, text)


SECRET = CONN + "\ndef own() -> List[String] = L.cells(open())\n"


def test_private_fields_are_read_as_the_module_that_asked_for_the_instance(tmp_path):
    (tmp_path / "lib.agc").write_text(LIB, encoding="utf-8")
    (tmp_path / "conn.agc").write_text('import L from "lib"\n\n' + SECRET, encoding="utf-8")
    owner = "puts(S.own())"
    stranger = "puts(L.cells(S.open()))"
    for lines in ([owner, stranger], [stranger, owner], [stranger]):
        main = tmp_path / "main.agc"
        main.write_text('import L from "lib"\nimport S from "conn"\n\ndef main() -> Void\n%s\nend\n' % "\n".join(
            "  " + line for line in lines), encoding="utf-8")
        found = check_paths([str(main)])[str(main)]
        assert (found["code"], PureWindowsPath(found["file"]).name, covered(main.read_text(), found["range"])) == (
            "CHECK-PRIVATE-FIELD", "main.agc", "S.open()"), lines


def test_the_module_of_the_private_fields_reads_them_through_a_template(tmp_path):
    (tmp_path / "lib.agc").write_text(LIB, encoding="utf-8")
    (tmp_path / "conn.agc").write_text('import L from "lib"\n\n' + SECRET, encoding="utf-8")
    (tmp_path / "main.agc").write_text('import S from "conn"\n\ndef main() -> Void\n  puts(S.own())\nend\n',
                                       encoding="utf-8")
    result = run(cli() + [str(tmp_path / "main.agc")])
    assert (result.code, result.stdout) == (0, '["id=1", "secret=s"]\n'), result.stderr


def test_one_instance_serves_every_module_that_asks_for_it(tmp_path):
    structs = "".join("struct S%d\n  a: Int\nend\n\n" % index for index in range(40))
    (tmp_path / "types.agc").write_text(structs + CELLS, encoding="utf-8")
    for module in range(30):
        calls = "".join("  n += Ty.cells(Ty.S%d(a: 1)).size\n" % index for index in range(40))
        (tmp_path / ("m%d.agc" % module)).write_text(
            'import Ty from "types"\n\ndef run() -> Int\n  n = 0\n%s  n\nend\n' % calls, encoding="utf-8")
    imports = "".join('import M%d from "m%d"\n' % (module, module) for module in range(30))
    total = " + ".join("M%d.run()" % module for module in range(30))
    main = tmp_path / "main.agc"
    main.write_text("%s\ndef main() -> Void\n  puts(%s)\nend\n" % (imports, total), encoding="utf-8")
    assert check_paths([str(main)])[str(main)] is None


def test_a_template_whose_own_body_fails_gives_no_problems_of_its_instances(tmp_path):
    source = program("puts(older(user))", templates=AGE.replace("value.age + 1", '1 + ""'))
    path = tmp_path / "main.agc"
    path.write_text(source, encoding="utf-8")
    line = source.split("\n").index("  puts(older(user))") + 1
    result = run(cli() + ["--json", "type-at", "--partial", "%s:%d:3" % (path, line)])
    assert result.code == 0, result.stderr
    assert [found["code"] for found in json.loads(result.stdout)["diagnostics"]] == ["CHECK-TYPE-MISMATCH"]


def test_a_problem_in_an_instance_names_the_field_and_the_call_that_asked_for_it(checked):
    source = program("puts(broken(user))", templates=BROKEN)
    found = checked(source)
    lines = source.split("\n")
    call = next(index for index, line in enumerate(lines) if "broken(user)" in line)
    assert '"name"' in found["labels"][0]["text"]
    assert ":%d:%d" % (call + 1, lines[call].index("broken(user)") + 1) in found["help"]


RUN = TYPES + CELLS + PICK + """def both[T](value: T) -> String = cells(value).join(" ")

def main() -> Void
  user = User(name: "Ana", age: 3)
  puts(both(user))
  puts(both(Box(label: "b", value: 7)))
  f: Fn[Box[String], List[String]] = &cells
  puts(f.call(Box(label: "c", value: "s")).join(" "))
  puts(pick(user, 1))
  puts(pick(Box(label: "d", value: 2), "t"))
end
"""


def test_each_instance_runs_with_its_own_types(tmp_path):
    path = tmp_path / "main.agc"
    path.write_text(RUN, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, "name=Ana age=3\nlabel=b value=7\nlabel=c value=s\nage\n1\nlabel\n1\n"
                                            ), result.stderr


def test_a_template_of_another_module_runs_for_a_struct_of_the_caller(tmp_path):
    (tmp_path / "lib.agc").write_text(LIB, encoding="utf-8")
    (tmp_path / "main.agc").write_text('import L from "lib"\n\n' + CONN + "\ndef main() -> Void\n"
                                       "  puts(L.cells(open()))\nend\n", encoding="utf-8")
    result = run(cli() + [str(tmp_path / "main.agc")])
    assert (result.code, result.stdout) == (0, '["id=1", "secret=s"]\n'), result.stderr


def test_a_template_of_one_entry_runs_in_the_next_in_the_repl(tmp_path):
    entries = TYPES + CELLS.replace("\n\n  out\n", "\n  out\n") + 'cells(User(name: "a", age: 1))\n' \
        'cells(Box(label: "b", value: 2))\n'
    result = run(cli() + ["repl"], stdin=entries, cwd=tmp_path)
    assert result.code == 0, result.stderr
    assert result.stdout.splitlines()[-2:] == ['=> ["name=a", "age=1"] : List[String]',
                                               '=> ["label=b", "value=2"] : List[String]']


def test_analysis_types_a_template_as_its_first_instance(tmp_path):
    source = TYPES + CELLS + "def main() -> Void\n  puts(cells(User(name: \"a\", age: 1)))\nend\n"
    template = next(function for function in analysis_bodies(tmp_path, source) if function["name"] == "cells")
    lets = [node for node in template["body"] if node["kind"] == "let"]
    assert [(node["text"], node["type"]["kind"]) for node in lets] == [("out", "builtin")]


def test_type_at_inside_a_template_answers_with_its_first_instance(tmp_path):
    path = tmp_path / "main.agc"
    path.write_text(RUN, encoding="utf-8")
    lines = RUN.split("\n")
    row = next(index for index, line in enumerate(lines) if "value[field]" in line)
    column = lines[row].index("value[field]") + 1
    result = run(cli() + ["type-at", "%s:%d:%d" % (path, row + 1, column)])
    assert result.code == 0, result.stderr
    assert result.stdout.split("\n")[0].endswith("value: Box[String]")


def test_a_codec_problem_in_an_instance_names_the_call_that_asked_for_it(checked):
    source = decoding('found: Result[Int] = from_json("1")', "puts(found)")
    found = checked(source)
    lines = source.split("\n")
    call = next(index for index, line in enumerate(lines) if 'from_json("1")' in line)
    assert found["help"].startswith("in from_json[Int], asked for at ")
    assert found["help"].endswith(":%d:%d" % (call + 1, lines[call].index('from_json("1")') + 1))


def test_type_at_of_t_codec_answers_with_the_first_instance(tmp_path):
    source = decoding('found: Result[User] = from_json("{}")', "puts(found)")
    path = tmp_path / "main.agc"
    path.write_text(source, encoding="utf-8")
    lines = source.split("\n")
    row = next(index for index, line in enumerate(lines) if "T.codec.decode" in line)
    result = run(cli() + ["type-at", "%s:%d:%d" % (path, row + 1, lines[row].index("T.codec") + 3)])
    assert result.code == 0, result.stderr
    assert result.stdout.split("\n")[0].endswith("Codec[User]"), result.stdout


def test_json_decode_of_a_type_parameter_in_a_template_points_to_its_codec(checked):
    found = checked(decoding().replace("JSON.schema(T).to_s", DECODE_T))
    assert (found["code"], "T.codec.decode" in found["help"]) == ("CHECK-NOT-DECODABLE", True)


PLAIN_DERIVATIONS = """@Derive(plain)
struct User
  name: String
end

@Derive(plain)
struct Holder
  codec: Codec[User]
end

@Derivation(plain)
def dump[T](value: T) -> Void
  IO.inspect(value)
end

@Derivation(plain)
def nest[T](value: T) -> Int
  return 0 if JSON.encode(value).size > 40

  1 + nest([value])
end

@Derivation(plain)
def from_json[T](text: String) -> Result[T] = T.codec.decode(text)

def main() -> Void
  Holder(codec: User.codec).dump
  puts(User(name: "a").nest)
  puts(User.from_json("{\\"name\\": \\"b\\"}"))
end
"""


def test_a_derivation_without_t_codec_stays_a_plain_generic_function(tmp_path):
    path = tmp_path / "main.agc"
    path.write_text(PLAIN_DERIVATIONS, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, 'Holder(codec: Codec.Info(name: "User", members: [StructMember(name: '
                                            '"name", type: "String")]))\n15\nok(User(name: "b"))\n'), result.stderr


READS = """@Derive(json_text)
struct User
  name: String
end

@Derivation(json_text)
def from_json[T](text: String) -> Result[T] = T.codec.decode(text)

@Derivation(json_text)
def twice[T](text: String) -> Result[T] = from_json(text)

@Derivation(json_text)
def in_lambda[T](text: String) -> Result[T]
  decode = ->(t: String) { T.codec.decode(t) }
  decode.call(text)
end

def keys(schema: JSON.Value) -> String = JSON.encode(schema.get("required").unwrap_or(JSON.null()))

@Derivation(json_text)
def required[T]() -> String = keys(JSON.schema(T))

def main() -> Void
  puts(User.twice("{\\"name\\": \\"a\\"}"))
  puts(User.in_lambda("{\\"name\\": \\"b\\"}"))
  puts(User.required)
end
"""


def test_t_codec_in_a_lambda_a_call_argument_and_a_called_derivation(tmp_path):
    path = tmp_path / "main.agc"
    path.write_text(READS, encoding="utf-8")
    result = run(cli() + [str(path)])
    assert (result.code, result.stdout) == (0, 'ok(User(name: "a"))\nok(User(name: "b"))\n["name"]\n'), result.stderr
