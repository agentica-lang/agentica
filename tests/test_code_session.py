"""The engine of a session (compiler/session/, vm/session.c), driven through Code.enter of std/code: the names,
declarations and tasks that live across entries, what is declared again, the imports that change on disk, the places of
the problems and the cost of an entry. The limits, the access and the end of a session are cases of
tests/std/code_test.agc and tests/test_std_code.py."""
import json
import re
import subprocess

import pytest

from tests.agentica_test import SKIP_BUILD, cli, run, skip
from tests.session_support import Session, code, entries, place, shown

UNKNOWN = "CHECK-UNKNOWN-NAME"
INCOMPLETE = "SESSION-INCOMPLETE"

LIB = """\
struct P
  x: Int
end

def make() -> P = P(x: 1)

def secret() -> Secret = Secret(v: 2)

private

struct Secret
  v: Int
end
"""


def values(answers):
    """The values of the entries that show one; every entry ran without a problem."""
    assert [code(answer) for answer in answers] == [None] * len(answers), answers
    return [answer["value"] for answer in answers if answer["value"] is not None]


def test_a_name_keeps_its_value_and_type_and_an_effect_runs_once(tmp_path):
    found = entries(tmp_path, "x = 1 + 2", "xs = [x, x * 10]", 'puts("once")', "xs.size + x", '"text"', "xs")
    assert [shown(answer) for answer in found[3:]] == [("5", "Int"), ('"text"', "String"), ("[3, 30]", "List[Int]")]
    assert [answer["output"] for answer in found] == ["", "", "once\n", "", "", ""]


def test_a_redefined_function_is_what_an_earlier_caller_calls(tmp_path):
    found = entries(tmp_path, "def f() -> Int = 1", "def g() -> Int = f() + 1", "g()", "def f() -> Int = 10", "g()")
    assert values(found) == ["2", "11"]


def test_earlier_declarations_keep_their_lines_when_a_type_comes_before_them_and_after_many_redefinitions(tmp_path):
    # Each declaration is parsed once at its place in the entry's file and again only when it moves (issue #1817): a
    # struct goes before the functions, and enough redefinitions of a long function number every declaration again.
    long = "def long() -> Int\n  n = 0\n" + "  n = n + 1\n" * 150 + "  n\nend"
    texts = ["def boom() -> Int\n  [1][5]\nend", "struct S\n  a: Int\nend", "boom()"]
    found = entries(tmp_path, *texts, *[long] * 12, "long() + S(a: 1).a", "boom()")
    assert [code(answer) for answer in found] == [None] * 2 + ["RUNTIME-INDEX-OUT-OF-RANGE"] + [None] * 13 + [
        "RUNTIME-INDEX-OUT-OF-RANGE"]
    assert found[15]["value"] == "151"
    assert [place(found[2]), place(found[16])] == [("entry 1", 2, 7)] * 2


def test_an_entry_of_declarations_alone_gives_its_own_problem_before_one_of_a_name_it_names(tmp_path):
    # The entry turns the type of `p` into a constant and has an unknown type of its own, which is the problem given.
    found = entries(tmp_path, "struct PP\n  x: Int\nend", "p = PP(x: 1)", "PP = 1\n\ndef k(p: Nope) -> Int = 1")
    assert (code(found[2]), place(found[2])) == ("CHECK-UNKNOWN-TYPE", ("code.agc", 3, 10))


def test_a_struct_with_an_attribute_has_its_derived_methods(tmp_path):
    (tmp_path / "lib.agc").write_text('@Derivation(row)\ndef to_row[T](value: T) -> String = "r"\n', encoding="utf-8")
    found = entries(tmp_path, "@Derive(key, from_map)\nstruct Dot\n  x: Int\nend", "Dot(x: 12).key", "x = 1",
                    "Dot(x: x).key", 'Dot.from_map({"x": "7"}).unwrap!.x',
                    '@Derivation(fields)\ndef fields[T](value: T) -> String = "f"',
                    "@Derive(fields)\nstruct Own\n  x: Int\nend", "Own(x: 1).fields", 'import L from "lib"',
                    "@Derive(L.row)\nstruct Far\n  x: Int\nend", "Far(x: 1).to_row")
    assert values(found) == ['"2:12"', '"1:1"', "7", '"f"', '"r"']


@pytest.mark.parametrize("text, wanted", [
    ("def f() -> Int", INCOMPLETE), ("[1,", INCOMPLETE), ("## doc", INCOMPLETE), ("@Derive(key)", INCOMPLETE),
    ("@Derive(L.row)", INCOMPLETE), ("t = <<~TEXT\n  one", INCOMPLETE), ("puts(@name)", "PARSE-UNEXPECTED-TOKEN"),
    ("@count = 1", "PARSE-UNEXPECTED-TOKEN"), ("  1 +* 2", "PARSE-UNEXPECTED-TOKEN"),
])
def test_a_text_that_ends_too_soon_is_told_from_a_wrong_one(tmp_path, text, wanted):
    found = entries(tmp_path, text, "1 + 1")
    assert (code(found[0]), found[1]["value"]) == (wanted, "2")


INNER = "struct S\n  a: Int\nend\n\ndef make() -> S = S(a: 1)\n"
OUTER = """\
import E from "inner"

type A = E.S

type Id = Int

type Pub = Secret

def make() -> A = E.make()

def secret() -> Secret = Secret(v: 9)

private

struct Secret
  v: Int
end
"""
MAKE = "x: D.A = D.make()"
OWN = "struct S\n  z: Int\nend"
UNKNOWN = "CHECK-UNKNOWN-NAME"


@pytest.mark.parametrize("texts, wanted", [
    (["type Id = Int", "i: Id = 4", "type Id = String", "i"], [UNKNOWN]),
    (["type Id = Int", "i: Id = 4", "type  Id  =  Int", "i"], [("4", "Int")]),
    (["type Id = Int", "i: Id = 4", "j = i", "type Id = String", "j"], [("4", "Int")]),
    (["import D from \"outer\"", "x = 1", MAKE, "x"], [("S(a: 1)", "S")]),
    (["import D from \"outer\"", "r: Result[D.A] = ok(D.make())", "r"], [("ok(S(a: 1))", "Result[S]")]),
    (["import D from \"outer\"", "type L = D.A", "x: L = D.make()", "x", "type L = Int", "x"],
     [("S(a: 1)", "S"), (None, None), UNKNOWN]),
    (["import D from \"outer\"", MAKE, OWN, "x", "S(z: 2)"], [("S(a: 1)", "S"), ("S(z: 2)", "S")]),
    (["import D from \"outer\"", OWN, "x = 1", "y = D.make()", "y", "x"], [UNKNOWN, ("1", "Int")]),
    (["import D from \"outer\"", "x: D.Pub = D.secret()", "x.v", "y = D.secret()", "y"],
     [("9", "Int"), (None, None), UNKNOWN]),
    (["import D from \"outer\"", "i: D.Id = 1", ("type Id = Int", "type Id = String"), "i + 1", "i"],
     [UNKNOWN, UNKNOWN]),
    (["import D from \"outer\"", "i: D.Id = 1", ("type Id = Int\n\n", ""), "i"], [UNKNOWN]),
    (["import D from \"outer\"", MAKE, ("type Id = Int", "type Id = String"), "x"], [("S(a: 1)", "S")]),
    pytest.param(["import An from \"std/analysis\"", "s: An.Session = An.open(An.workspace())",
                  "c: An.Checked = An.check(s, \"inner.agc\")",
                  "o: Result[An.Outline] = An.outline(s, \"inner.agc\")", "o.unwrap!.version == c.version"],
                 [("true", "Bool")], marks=pytest.mark.slow),
])
def test_a_name_with_a_written_type_gives_a_value_of_that_type_or_is_gone(tmp_path, texts, wanted):
    (tmp_path / "inner.agc").write_text(INNER, encoding="utf-8")
    (tmp_path / "outer.agc").write_text(OUTER, encoding="utf-8")
    found = []
    with Session(tmp_path) as session:
        for text in texts:
            if isinstance(text, tuple):
                (tmp_path / "outer.agc").write_text(OUTER.replace(*text), encoding="utf-8")
            else:
                found.append(shown(session.enter(text)))
    assert found[-len(wanted):] == wanted


def test_a_type_declared_again_drops_the_names_that_hold_it(tmp_path):
    found = entries(tmp_path, "struct P\n  x: Int\nend", "struct Q\n  p: P\nend", "enum E\n  A\nend",
                    "struct S\n  e: E\nend", "p = P(x: 7)\nq = Q(p: p)\ns = S(e: E.A)\nn = 1",
                    "struct  P\n  x:   Int\nend", "p.x + q.p.x", "struct P\n  s: String\n  x: Int\nend",
                    "p", "q", "s", "enum E\n  A\n  B\nend", "s", 'Q(p: P(s: "a", x: n)).p.x', "S(e: E.B)")
    assert [shown(answer) for answer in found[6:]] == [
        ("14", "Int"), (None, None), UNKNOWN, UNKNOWN, ("S(e: E.A)", "S"), (None, None), UNKNOWN, ("1", "Int"),
        ("S(e: E.B)", "S")]


def test_a_type_declared_again_the_same_drops_no_name(tmp_path):
    same = "struct P\n  x: Int\nend"
    found = entries(tmp_path, same, "p = P(x: 1)", "p = 5", same + "\n\nputs(p.nope)", same + "\n\np = 5", "p.x",
                    "struct P[T]\n  x: T\nend\n\nputs(p.x)", "P(x: 2).x")
    assert [code(answer) for answer in found[2:5]] == ["CHECK-TYPE-MISMATCH", "CHECK-UNKNOWN-FIELD",
                                                       "CHECK-TYPE-MISMATCH"]
    assert [shown(answer) for answer in found[5:]] == [("1", "Int"), UNKNOWN, ("2", "Int")]


def test_a_codec_outlives_a_type_declared_again(tmp_path):
    found = entries(tmp_path, "struct P\n  x: Int\nend", "struct  P\n  y: Int\nend",
                    'P.codec.decode("{\\"y\\": 1}")', "P.codec")
    assert [shown(answer) for answer in found[2:]] == [("ok(P(y: 1))", "Result[P]"), ("Codec[P]", "Codec[P]")]


def test_a_task_of_one_entry_sends_to_a_later_one(tmp_path):
    found = entries(tmp_path, "ch: Channel[Int] = Channel.new(4)",
                    "t = Task.spawn do\n  Task.sleep(20)\n  ch.send(41, 5000).unwrap!\nend",
                    "ch.recv(5000).unwrap! + 1")
    assert values(found) == ["42"]


def test_a_constant_is_built_once_and_can_be_declared_again(tmp_path):
    found = entries(tmp_path, "LIMIT = [1, 2, 3]", "LIMIT.size", "def over() -> Int = LIMIT.size * 10", "LIMIT = [1]",
                    "over() + LIMIT.size")
    assert values(found) == ["3", "11"]


def test_a_function_that_did_not_change_calls_the_current_ones_and_reads_constants_set_later(tmp_path):
    found = entries(tmp_path, "LIMIT = [1, 2, 3]", "def size() -> Int = [0].map { |v: Int| v + LIMIT.size }[0]",
                    "def over() -> Int = size() + 1", 'def shown() -> String = "#{over()}"', "shown()",
                    "def size() -> Int = 10", "shown()", "LIMIT = [1]", "def size() -> Int = LIMIT.size", "over()")
    assert values(found) == ['"4"', '"11"', "2"]


def test_a_function_with_a_template_calls_the_current_function_its_tags_name(tmp_path):
    found = entries(tmp_path, 'import EAG from "std/eag"', "def g() -> Int = 1",
                    "def shown() -> String\n  <<~EAG\n    v=<%= g() %>\n  EAG\nend\n", "shown()",
                    "def g() -> Int = 2", "shown()")
    assert values(found) == ['"v=1\\n"', '"v=2\\n"']


def test_a_function_that_did_not_change_calls_one_declared_again_with_its_constant(tmp_path):
    found = entries(tmp_path, "def g() -> Int = 1", "def f() -> Int = g()", "f()",
                    "KK = 3\n\ndef g() -> Int = KK\n\nstruct Q\n  x: Int\nend\n", "def z() -> Int = 0", "f()")
    assert values(found) == ["1", "3"]


def test_callers_declared_before_their_callees_call_the_current_ones(tmp_path):
    chain = ["def e() -> Int = 1", "def d() -> Int = e() + 1", "def c() -> Int = d() + 1", "def b() -> Int = c() + 1",
             "def a() -> Int = b() + 1"]
    assert values(entries(tmp_path, *chain, *reversed(chain), "def e() -> Int = 100", "a()")) == ["104"]


def test_a_name_changes_type_only_with_a_type_written(tmp_path):
    found = entries(tmp_path, "x = 1", 'x = "text"', "x", 'x: String = "now"', "x")
    assert [shown(answer) for answer in found[1:]] == ["CHECK-TYPE-MISMATCH", ("1", "Int"), (None, None),
                                                       ('"now"', "String")]


def test_an_entry_has_a_private_part_and_an_import_the_session_has(tmp_path):
    (tmp_path / "lib").mkdir()
    (tmp_path / "lib" / "m.agc").write_text(LIB, encoding="utf-8")
    text = ('import M from "lib/../lib/m"\n\ndef twice(n: Int) -> Int = helper(n) * 2\n\n'
            "def words() -> String\n  <<~TEXT\n    private\n    two\n  TEXT\nend\n\nprivate\n\n"
            "def helper(n: Int) -> Int = n + M.make().x\n")
    found = entries(tmp_path, 'import M from "./lib/m"', text, "twice(3) + M.make().x", "words()",
                    text + '\ndef broken() -> Int = "s"')
    assert values(found[:4]) == ["9", '"private\\ntwo\\n"']
    assert (code(found[4]), place(found[4])) == ("CHECK-TYPE-MISMATCH", ("code.agc", 16, 23))


def test_an_imported_file_edited_on_disk_is_read_again(tmp_path):
    (tmp_path / "m.agc").write_text("def g() -> Int = 1\n", encoding="utf-8")
    with Session(tmp_path) as session:
        first = [session.enter(text) for text in ('import M from "./m"', "M.g()", "def k() -> Int = M.g() + 10", "k()")]
        (tmp_path / "m.agc").write_text("\n\n\n\ndef g() -> Int = 2\n\ndef h() -> Int = g() + 1\n", encoding="utf-8")
        later = [session.enter(text) for text in ("M.g()", "M.h()", "1 + 1", "k()")]
    assert values(first) == ["1", "11"]
    assert values(later) == ["2", "3", "2", "12"]


def test_an_entry_takes_the_names_it_names(tmp_path):
    found = entries(tmp_path, "n = 1", 's = "a"', "if true\n  n += 1\nend", '"#{s}-#{n}"', "f = ->(k: Int) { k + n }",
                    "[1].map(f).first", "def g() -> Int = 3", "n")
    assert values(found) == ['"a-2"', "3", "2"]


def test_names_the_session_writes_are_refused(tmp_path):
    found = entries(tmp_path, "agc_shown_ = 1", "[1,\n  AgcEntry3]", "def agc_entry_1() -> Int = 1")
    assert [code(answer) for answer in found] == ["SESSION-RESERVED-NAME"] * 3
    assert [place(answer) for answer in found] == [("code.agc", 1, 1), ("code.agc", 2, 3), ("code.agc", 1, 5)]


def test_a_crash_keeps_no_name_and_no_answer_shows_the_code_around_an_entry(tmp_path):
    found = entries(tmp_path, "xs = [1]", "xs[5]", "z = 2\nxs[9]", "def f(n: Int) -> Int = n / 0", "f(1)",
                    "Task.cancel(Task.current)", "z", "return 1", "x: Nope = 1")
    assert [code(answer) for answer in found] == [
        None, "RUNTIME-INDEX-OUT-OF-RANGE", "RUNTIME-INDEX-OUT-OF-RANGE", None, "RUNTIME-DIVISION-BY-ZERO",
        "RUNTIME-TASK-CANCELLED", UNKNOWN, "CHECK-TYPE-MISMATCH", "CHECK-UNKNOWN-TYPE"]
    assert [place(found[k]) for k in (2, 4)] == [("code.agc", 2, 4), ("entry 4", 1, 26)]
    assert not re.search("agc_entry|AgcEntry|serve", json.dumps(found))


def test_a_type_of_an_imported_file_is_its_own(tmp_path):
    (tmp_path / "lib.agc").write_text(LIB, encoding="utf-8")
    found = entries(tmp_path, 'import M from "lib"', "a = M.make()", "struct P\n  y: String\nend", "a.x",
                    "b = M.secret()", "M.secret()", "b")
    assert values(found[:6]) == ["1", "Secret(v: 2)"]
    assert code(found[6]) == UNKNOWN


def test_json_decode_builds_the_current_type_of_a_name(tmp_path):
    found = entries(tmp_path, "struct P\n  x: Int\nend", "p = P(x: 1)",
                    'p == JSON.decode("{\\"x\\": 1}", P).unwrap!', "struct P\n  x: Int\n  y: Int = 3\nend",
                    'JSON.decode("{\\"x\\": 1}", P).unwrap!', "struct Box[T]\n  v: T\nend",
                    'JSON.decode("{\\"v\\": {\\"x\\": 4}}", Box[P]).unwrap!', "struct Box[T]\n  w: T\nend",
                    'JSON.decode("{\\"w\\": 2}", Box[Int]).unwrap!', "enum P\n  A\nend")
    assert values(found[:9]) == ["true", "P(x: 1, y: 3)", "Box(v: P(x: 4, y: 3))", "Box(w: 2)"]
    assert (code(found[9]), place(found[9])) == ("SESSION-KIND-CHANGE", ("code.agc", 1, 1))


def test_enum_parse_names_the_cases_of_its_enum(tmp_path):
    found = entries(tmp_path, "enum C\n  G\n  H\nend", 'C.parse("H")', "enum D\n  X\n  Y\nend", 'D.parse("Y")',
                    'C.parse("H")', "def d_of(s: String) -> Result[D] = D.parse(s)", 'd_of("X")', 'D.parse("Q").ok?',
                    "enum D\n  V\n  W\nend", 'd_of("W")')
    assert values(found) == ["ok(C.H)", "ok(D.Y)", "ok(C.H)", "ok(D.X)", "false", "ok(D.W)"]


C_TYPES = """\
struct Point
  x: Int
end

extern "libnothing.so"
  struct Pair
    x: C.Int32
    y: C.Int32
  end

  def swap(p: Pair) -> Pair
end

extern module "/nothing/module.so"
  def flip(point: Point) -> Point
end

def swapped() -> String = swap(Pair(x: 1, y: 2)).inspect

def flipped() -> String = flip(Point(x: 1)).inspect
"""


def test_native_code_of_an_imported_file_is_refused_at_its_place(tmp_path):
    (tmp_path / "peer.agc").write_text(C_TYPES, encoding="utf-8")
    found = entries(tmp_path, "struct A\n  x: Int\n  y: Int\nend\n\nenum K\n  P\n  Q\nend\n\na = A(x: 1, y: 2)",
                    'import P from "peer"', "a.y")
    assert (code(found[1]), place(found[1])) == ("RUNTIME-NATIVE-DENIED", ("peer.agc", 11, 3))
    assert found[2]["value"] == "2"


OLD_TYPES = """\
struct P
  x: Int
end

enum E
  A
  B
end

struct Box[T]
  v: T
end

def p_of(s: String) -> String = JSON.decode(s, P).unwrap!.inspect

def e_of(s: String) -> String = JSON.decode(s, E).unwrap!.inspect

def box_of(s: String) -> String = JSON.decode(s, Box[Int]).unwrap!.inspect
"""

NEW_TYPES = """\
struct P
  x: Int
  label: String = "new"
end

enum E
  A
  B
  C
end

struct Box[T]
  v: T
  w: Int = 7
end

def p_of(s: String) -> String = JSON.decode(s, P).unwrap!.inspect

def e_of(s: String) -> String = JSON.decode(s, E).unwrap!.inspect

def box_of(s: String) -> String = JSON.decode(s, Box[Int]).unwrap!.inspect
"""

DECODES = 'p_of("{\\"x\\": 5}") + " " + e_of("{\\"tag\\": \\"B\\", \\"values\\": []}") + " " + box_of("{\\"v\\": 1}")'


def test_code_of_a_type_declared_again_decodes_the_type_it_was_compiled_with(tmp_path):
    found = entries(tmp_path, OLD_TYPES, "ch: Channel[Int] = Channel.new(1)",
                    f"t = Task.spawn do\n  ch.recv(10000).unwrap!\n  {DECODES}\nend", NEW_TYPES,
                    "ch.send(1, 10000).unwrap!", "Task.await(t)", DECODES, 'JSON.schema(P).to_s.include?("label")')
    assert values(found) == ['"P(x: 5) E.B Box(v: 1)"', '"P(x: 5, label: \\"new\\") E.B Box(v: 1, w: 7)"', "true"]


# The same declarations and steps as a session and as one file: each value the session shows is the line the file
# prints for it.
DECLARATIONS = [
    "struct Item\n  name: String\n  tags: List[String] = []\nend",
    "enum Shape\n  Circle(Float)\n  Square(Float)\nend",
    "def area(shape: Shape) -> Float\n  case shape\n    Shape.Circle(r) -> 3.0 * r * r\n"
    "    Shape.Square(a) -> a * a\n  end\nend",
]
STEPS = [
    ("items", '[Item(name: "a"), Item(name: "b", tags: ["x"])]'),
    (None, "items.map { |item| item.name }"),
    (None, "items[1]"),
    ("total", "area(Shape.Square(2.0)) + area(Shape.Circle(1.0))"),
    (None, "total * 2.0"),
    (None, 'items[0] == JSON.decode("{\\"name\\": \\"a\\"}", Item).unwrap!'),
    (None, '{"k": items.size}'),
    (None, '"#{items[0].name}-#{total}"'),
]


def test_a_session_gives_the_values_that_one_file_gives(tmp_path):
    lines = [f"{name} = {value}" if name else value for name, value in STEPS]
    found = values(entries(tmp_path, *DECLARATIONS, *lines))
    body = [f"  {name} = {value}" if name else f"  puts(({value}).inspect)" for name, value in STEPS]
    source = tmp_path / "whole.agc"
    source.write_text("\n\n".join(DECLARATIONS) + "\n\ndef main() -> Void\n" + "\n".join(body) + "\nend\n",
                      encoding="utf-8")
    whole = run([*cli(), str(source)], cwd=tmp_path)
    assert whole.code == 0, whole.stderr
    assert found == whole.stdout.splitlines()
    assert len(found) == 6


def test_an_unknown_name_is_checked_with_every_name(tmp_path):
    assert '"total"' in entries(tmp_path, "total = 1", "totl + 1")[1]["problem"]["message"]


def test_a_statement_takes_the_lines_of_its_heredocs(tmp_path):
    found = entries(tmp_path, "t = <<~TEXT\n  one\n  two\nTEXT", "u = [<<~A, <<~B]\n  a\n  b\nA\n  c\n  d\nB",
                    "w = <<~TEXT\n  three\n  TEXT  \n  four\nTEXT\n", "t + u[1] + w")
    assert values(found) == ['"one\\ntwo\\nc\\nd\\nthree\\nTEXT  \\nfour\\n"']


def test_a_type_written_over_several_lines_takes_one_line_of_the_session(tmp_path):
    found = entries(tmp_path, 'm: Map[ # of names, "]"\n  String,\n  Int # each\n] = {"a": 1}', "i: Int = m", "m",
                    "if true\n  1\n  m.nope\nend")
    assert [shown(answer) for answer in found[1:3]] == ["CHECK-TYPE-MISMATCH", ('{"a": 1}', "Map[String, Int]")]
    assert (code(found[3]), place(found[3])) == ("CHECK-UNKNOWN-METHOD", ("code.agc", 3, 3))


def test_a_builtin_record_that_only_a_later_entry_uses_is_built(tmp_path):
    # The VM finds the structs of the Time records again when a later entry grows the program (vm/session.c).
    assert values(entries(tmp_path, "x = 1", "d = Time.Date.new(2024, 2, 29).unwrap!", "d.day")) == ["29"]


def traced(folder, texts, categories="sched,loader"):
    """The answers to TEXTS, and the traces (AGENTICA_VM_TRACE) of the three processes by the size of their first
    program: the child that runs the entries, the driver of the test and the front end that compiles them."""
    if b"trace off" in subprocess.run([*cli(), "--version"], stdout=subprocess.PIPE, timeout=60).stdout:
        skip(SKIP_BUILD, "the CLI was built with TRACE=0")
    logs = folder / "logs"
    logs.mkdir(parents=True)
    found = entries(folder, *texts, env={"AGENTICA_VM_TRACE": categories, "AGENTICA_VM_TRACE_FILE": logs / "{pid}.log"})
    traces = [path.read_text(encoding="utf-8") for path in logs.iterdir()]
    assert len(traces) == 3
    assert all(loads(trace) for trace in traces), "a trace of the session is empty or cut: it has no loader line"
    return found, sorted(traces, key=lambda trace: loads(trace)[0])


def loads(trace):
    """The bytes of each program that the process of TRACE loaded."""
    return [int(size) for size in re.findall(r" loader file bytes=(\d+)", trace)]


def cost(trace):
    """The steps and the builtin cost of the turns of TRACE."""
    return sum(int(steps) + int(cost) for steps, cost in re.findall(r" sched turn task=\d+ steps=(\d+) cost=(\d+)",
                                                                    trace))


def test_the_child_keeps_no_value_in_young_chunks(tmp_path):
    """The answer of an entry outlives its task, whose young chunks do not (vm/launch.c)."""
    loop = 't = 0\nfor i in 0...300000\n  t += "item-#{i}-padding-text".size\nend\nt'
    _, (child, *_) = traced(tmp_path, [loop], "gc,loader")
    assert " gc evacuate " not in child


def test_a_failed_entry_costs_one_more_check_however_many_names_have_a_written_type(tmp_path):
    costs = []
    long = "def long() -> Void\n" + "".join(f"  puts({k})\n" for k in range(200)) + "end"
    for form in ("v{0} = {1}{2}{3}", "v{0}: {4}Int{3} = {1}{2}{3}"):
        names = [form.format(k, "[" * k, k, "]" * k, "List[" * k) for k in range(20)] + [long]
        failing = f"nope({', '.join(f'v{k}' for k in range(20))})"
        folder = tmp_path / str(len(costs))
        _, before = traced(folder / "before", names)
        found, after = traced(folder / "after", [*names, failing])
        assert code(found[-1]) == UNKNOWN
        costs.append(cost(after[2]) - cost(before[2]))
    # The second is 1.9 times the first. With a check for each name it was 13 times.
    assert costs[1] < 3 * costs[0]


def test_a_session_starts_under_the_profile_trace(tmp_path):
    found, (child, *others) = traced(tmp_path, ["x = 1", "x + 1"], "profile,loader")
    assert values(found) == ["2"]
    assert "session ignores profile" in child and " profile total " not in child
    # Windows ends the front end at once when the session closes, before it writes its own.
    assert any(" profile total " in trace for trace in others)


@pytest.mark.slow
def test_the_cost_of_an_entry_does_not_grow_with_the_session(tmp_path):
    # Each entry binds a name. The counts are the same on every run, whatever the load of the machine: the second 400
    # entries cost the front end 1.05 times the first 400, and each file the child loads stays near 480 bytes. An entry
    # that compiled and wrote the whole session again took 25 times longer at the end, and a child that loaded the
    # whole program again loaded a file that grew with each entry.
    costs = []
    for count in (1, 400, 800):
        found, (child, _, front) = traced(tmp_path / str(count), [f"x{k} = {k}" for k in range(count)])
        assert values(found) == []
        costs.append(cost(front))
    start, half, whole = costs
    assert whole - half < 1.25 * (half - start)
    grown = loads(child)[1:]
    assert len(grown) == 800 and max(grown[-50:]) < 1.5 * max(grown[:50])
