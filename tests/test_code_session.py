"""`agentica repl` through the product CLI, with piped input: the names, declarations and tasks that live across
entries, redefinition, the problems that leave the session as it was, the commands and the exit statuses. The cases
read the `--json` answers (one object per entry or command) and assert values, types, codes and lines, never message
text; one case reads the plain form."""
import json
import queue
import re
import subprocess
import threading
import time

import pytest

from tests.agentica_test import (NO_CHECK_MODE, RUN_TIMEOUT, TARGET_OS, WINDOWS, cli, host_only, run, scaled,
                                 vm_environment, SKIP_BUILD, skip)
from tests.test_vm_native import NATIVE_CALLS, literal, shared_library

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


def repl(tmp_path, *lines, json_style=True, env=None, timeout=RUN_TIMEOUT):
    words = [*cli(), "repl", "--json"] if json_style else [*cli(), "repl"]
    return run(words, stdin="".join(line + "\n" for line in lines), cwd=tmp_path, env=vm_environment(env),
               timeout=timeout)


class Interactive:
    """`agentica repl --json` fed one entry at a time; each answer is read within a timeout."""

    def __init__(self, tmp_path):
        self.child = subprocess.Popen([*cli(), "repl", "--json"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      text=True, cwd=tmp_path)
        self.lines = queue.Queue()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.child.stdout:
            self.lines.put(line)

    def ask(self, entry):
        self.child.stdin.write(entry + "\n")
        self.child.stdin.flush()
        return json.loads(self.lines.get(timeout=30))

    def close(self):
        try:
            self.child.stdin.close()
        except OSError:
            pass
        return self.child.wait(timeout=60)


def answers(got):
    return [json.loads(line) for line in got.stdout.splitlines()]


def code(answer):
    return answer["diagnostic"]["code"]


def start(answer):
    return answer["diagnostic"]["range"]["start"]


def place(answer):
    found = answer["diagnostic"]["range"]
    return found["start"]["line"], found["start"]["column"], found["end"]["line"], found["end"]["column"]


def test_a_name_keeps_its_value_and_type_across_entries(tmp_path):
    got = repl(tmp_path, "x = 1 + 2", "xs = [x, x * 10]", "xs.size + x", '"text"')
    found = answers(got)
    assert got.code == 0, got.stderr
    assert [answer["ok"] for answer in found] == [True] * 4
    assert found[0]["bound"] == {"x": "Int"} and found[1]["bound"] == {"xs": "List[Int]"}
    assert (found[2]["value"], found[2]["type"]) == ("5", "Int")
    assert (found[3]["value"], found[3]["type"]) == ('"text"', "String")
    assert [answer["line"] for answer in found] == [1, 2, 3, 4]


@pytest.mark.slow
@host_only(WINDOWS, NO_CHECK_MODE)
def test_a_long_session_keeps_its_answers_when_young_chunks_lose_their_pages(tmp_path):
    """Each print of 3 KB may park the session's task with the answer of the entry before in hand (vm/session.c),
    which no evacuation follows: the session child runs without young chunks whatever AGENTICA_GC_YOUNG says. With
    them, in the check mode, the read of that answer faults."""
    entries = [line for k in range(3000)
               for line in ('puts("line %d " + ("x" * 3000))' % k, 'v%d = "val-%d-" * 3' % (k % 50, k))]
    result = repl(tmp_path, *entries, json_style=False, env={"AGENTICA_GC_YOUNG": "check"}, timeout=scaled(600))
    lines = result.stdout.splitlines()
    assert (result.code, len(lines), lines[-1]) == (0, 3000, "line 2999 " + "x" * 3000), result.stderr[:300]


def test_an_effect_runs_once(tmp_path):
    got = repl(tmp_path, 'puts("once")', "n = 1", "n + 1")
    assert got.stderr.count("once") == 1
    assert answers(got)[2]["value"] == "2"


def test_a_redefined_function_is_what_an_earlier_caller_calls(tmp_path):
    got = repl(tmp_path, "def f() -> Int = 1", "def g() -> Int = f() + 1", "g()", "def f() -> Int = 10", "g()")
    found = answers(got)
    assert found[0]["declared"] == ["f"]
    assert (found[2]["value"], found[4]["value"]) == ("2", "11")


def test_earlier_declarations_keep_their_lines_when_a_type_comes_before_them_and_after_many_redefinitions(tmp_path):
    # Each declaration is parsed once at its place in the entry's file and again only when it moves (issue #1817): a
    # struct goes before the functions, and enough redefinitions of a long function number every declaration again.
    long = "def long() -> Int\n  n = 0\n" + "  n = n + 1\n" * 150 + "  n\nend"
    entries = ["def boom() -> Int\n  [1][5]\nend", "struct S\n  a: Int\nend", "boom()"]
    entries += [long] * 12 + ["long() + S(a: 1).a", "boom()"]
    found = answers(repl(tmp_path, *entries))
    assert [answer["ok"] for answer in found] == [True, True, False] + [True] * 13 + [False]
    assert found[15]["value"] == "151"
    for crash in (found[2], found[16]):
        assert [(frame["function"], frame["line"]) for frame in crash["diagnostic"]["stack"]] == [("boom", 2)], crash


def test_the_span_of_a_declaration_ends_where_a_file_ends_it(tmp_path):
    # A declaration is parsed alone (issue #1817), with the line break that ends it in the file.
    found = answers(repl(tmp_path, "struct S\n  a: Int\nend", "def f() -> Int\n  x = 1\nend"))
    assert code(found[1]) == "CHECK-MISSING-RETURN"
    assert place(found[1]) == (4, 1, 6, 1)


def test_an_entry_of_declarations_alone_gives_its_own_problem_before_one_of_a_name_it_names(tmp_path):
    # The entry turns the type of `p` into a constant and has an unknown type of its own, which is the problem given.
    (tmp_path / "y.agc").write_text("PP = 1\n\ndef k(p: Nope) -> Int = 1\n", encoding="utf-8")
    found = answers(repl(tmp_path, "struct PP\n  x: Int\nend", "p = PP(x: 1)", ":load y.agc"))
    assert code(found[2]) == "CHECK-UNKNOWN-TYPE"
    assert place(found[2]) == (3, 10, 3, 14)


def test_a_struct_with_an_attribute_has_its_derived_methods(tmp_path):
    # The attribute needs no import of std/derive; the struct comes on the line after it, in the same entry.
    found = answers(repl(tmp_path, "@Derive(key, from_map)", "struct Dot\n  x: Int\nend", "Dot(x: 12).key", "x = 1",
                         "Dot(x: x).key", 'Dot.from_map({"x": "7"}).unwrap!.x'))
    assert [answer["ok"] for answer in found] == [True] * 5, found
    assert (found[1]["value"], found[3]["value"], found[4]["value"]) == ('"2:12"', '"1:1"', "7")


def test_a_derivation_of_the_session_gives_its_method(tmp_path):
    # `@Derivation` waits for its def on the next line, as `@Derive` waits for its struct.
    found = answers(repl(tmp_path, "@Derivation(fields)", 'def fields[T](value: T) -> String = "f"',
                         "@Derive(fields)", "struct Dot\n  x: Int\nend", "Dot(x: 1).fields"))
    assert [answer["ok"] for answer in found] == [True] * 3, found
    assert found[2]["value"] == '"f"'


def test_a_derivation_of_an_imported_file_gives_its_method(tmp_path):
    # `@Derive(L.row)` waits for its struct as a bare name does.
    (tmp_path / "lib.agc").write_text('@Derivation(row)\ndef to_row[T](value: T) -> String = "r"\n',
                                      encoding="utf-8")
    found = answers(repl(tmp_path, 'import L from "lib"', "@Derive(L.row)", "struct Dot\n  x: Int\nend",
                         "Dot(x: 1).to_row"))
    assert [answer["ok"] for answer in found] == [True] * 3, found
    assert found[2]["value"] == '"r"'


def test_an_at_sign_that_starts_no_attribute_is_a_problem_at_once(tmp_path):
    found = answers(repl(tmp_path, "puts(@name)", "@count = 1", "1 + 1"))
    assert [code(answer) for answer in found[:2]] == ["PARSE-UNEXPECTED-TOKEN"] * 2
    assert found[2]["value"] == "2"


def test_a_redefined_struct_drops_the_names_of_its_old_shape(tmp_path):
    got = repl(tmp_path, "struct P\n  a: Int\nend", "p = P(a: 1)", "n = 2",
               "struct P\n  a: Int\n  b: Int\nend", "p", "P(a: n, b: 3)")
    found = answers(got)
    assert found[3]["dropped"] == ["p"]
    assert code(found[4]) == "CHECK-UNKNOWN-NAME"
    assert found[5]["value"] == "P(a: 2, b: 3)"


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


@pytest.mark.parametrize("entries, wanted", [
    (["type Id = Int", "i: Id = 4", "type Id = String", "i"], [UNKNOWN]),
    (["type Id = Int", "i: Id = 4", "type  Id  =  Int", "i"], [("4", "Int")]),
    (["type Id = Int", "i: Id = 4", "j = i", "type Id = String", "j"], [("4", "Int")]),
    (["import D from \"outer\"", "x = 1", MAKE, "x"], [("S(a: 1)", "S")]),
    (["import D from \"outer\"", "r: Result[D.A] = ok(D.make())", "r"], [("ok(S(a: 1))", "Result[S]")]),
    (["import D from \"outer\"", "type L = D.A", "x: L = D.make()", "x", "type L = Int", "x"],
     [("S(a: 1)", "S"), None, UNKNOWN]),
    (["import D from \"outer\"", MAKE, OWN, "x", "S(z: 2)"], [("S(a: 1)", "S"), ("S(z: 2)", "S")]),
    (["import D from \"outer\"", OWN, "x = 1", "y = D.make()", "y", "x"], [UNKNOWN, ("1", "Int")]),
    (["import D from \"outer\"", "x: D.Pub = D.secret()", "x.v", "y = D.secret()", "y"],
     [("9", "Int"), None, UNKNOWN]),
    (["import D from \"outer\"", "i: D.Id = 1", ("type Id = Int", "type Id = String"), "i + 1", "i"],
     [UNKNOWN, UNKNOWN]),
    (["import D from \"outer\"", "i: D.Id = 1", ("type Id = Int\n\n", ""), "i"], [UNKNOWN]),
    (["import D from \"outer\"", MAKE, ("type Id = Int", "type Id = String"), "x"], [("S(a: 1)", "S")]),
    pytest.param(["import An from \"std/analysis\"", "s: An.Session = An.open(An.workspace())",
                  "c: An.Checked = An.check(s, \"inner.agc\")",
                  "o: Result[An.Outline] = An.outline(s, \"inner.agc\")", "o.unwrap!.version == c.version"],
                 [("true", "Bool")], marks=pytest.mark.slow),
])
def test_a_name_with_a_written_type_gives_a_value_of_that_type_or_is_gone(tmp_path, entries, wanted):
    (tmp_path / "inner.agc").write_text(INNER, encoding="utf-8")
    (tmp_path / "outer.agc").write_text(OUTER, encoding="utf-8")
    session = Interactive(tmp_path)
    found = []
    try:
        for entry in entries:
            if isinstance(entry, tuple):
                (tmp_path / "outer.agc").write_text(OUTER.replace(*entry), encoding="utf-8")
                continue
            for line in entry.split("\n")[:-1]:
                session.child.stdin.write(line + "\n")
            answer = session.ask(entry.split("\n")[-1])
            found.append(answer["diagnostic"]["code"] if "diagnostic" in answer
                         else (answer["value"], answer["type"]) if "value" in answer else None)
    finally:
        session.close()
    assert found[-len(wanted):] == wanted


def test_an_alias_declared_again_tells_the_names_it_drops(tmp_path):
    found = answers(repl(tmp_path, "type Id = Int", "x: Id = 2", "type Id = String", ":type x"))
    assert (found[2]["dropped"], code(found[3])) == (["x"], UNKNOWN)


def test_a_codec_outlives_a_type_declared_again(tmp_path):
    found = answers(repl(tmp_path, "struct P\n  x: Int\nend", "struct  P\n  y: Int\nend",
                         'P.codec.decode("{\\"y\\": 1}")', "P.codec"))
    assert [(answer["value"], answer["type"]) for answer in found[2:]] == [
        ("ok(P(y: 1))", "Result[P]"), ("Codec[P]", "Codec[P]")]


def test_an_entry_finds_no_parent_channel(tmp_path):
    found = answers(repl(tmp_path, 'Process.parent_send("{\\"ok\\":true}\\n", 1000).ok?',
                         "Process.parent_read_line(1000).ok?", "1"))
    assert [answer["value"] for answer in found] == ["false", "false", "1"]


def test_a_task_of_one_entry_sends_to_a_later_one(tmp_path):
    got = repl(tmp_path, "ch: Channel[Int] = Channel.new(4)",
               "t = Task.spawn do\n  Task.sleep(20)\n  ch.send(41, 5000).unwrap!\nend", "ch.recv(5000).unwrap! + 1")
    found = answers(got)
    assert found[1]["bound"] == {"t": "Task[Void]"}
    assert found[2]["value"] == "42"


def test_a_constant_is_built_once_and_can_be_declared_again(tmp_path):
    got = repl(tmp_path, "LIMIT = [1, 2, 3]", "LIMIT.size", "def over() -> Int = LIMIT.size * 10", "LIMIT = [1]",
               "over() + LIMIT.size")
    found = answers(got)
    assert found[1]["value"] == "3"
    assert found[4]["value"] == "11"


def test_a_function_that_did_not_change_calls_the_current_ones_and_reads_constants_set_later(tmp_path):
    got = repl(tmp_path, "LIMIT = [1, 2, 3]", "def size() -> Int = [0].map { |v: Int| v + LIMIT.size }[0]",
               "def over() -> Int = size() + 1",
               "def shown() -> String = \"#{over()}\"", "shown()", "def size() -> Int = 10", "shown()",
               "LIMIT = [1]", "def size() -> Int = LIMIT.size", "over()")
    found = answers(got)
    assert [found[i]["value"] for i in (4, 6, 9)] == ['"4"', '"11"', "2"]


def test_a_function_with_a_template_calls_the_current_function_its_tags_name(tmp_path):
    got = repl(tmp_path, 'import EAG from "std/eag"', "def g() -> Int = 1",
               "def shown() -> String\n  <<~EAG\n    v=<%= g() %>\n  EAG\nend\n", "shown()", "def g() -> Int = 2", "shown()")
    found = answers(got)
    assert [found[3]["value"], found[5]["value"]] == ['"v=1\\n"', '"v=2\\n"']


def test_a_function_that_did_not_change_calls_one_a_loaded_file_declares_again(tmp_path):
    (tmp_path / "a.agc").write_text("KK = 3\n\ndef g() -> Int = KK\n\nstruct Q\n  x: Int\nend\n", encoding="utf-8")
    got = repl(tmp_path, "def g() -> Int = 1", "def f() -> Int = g()", "f()", ":load a.agc", "def z() -> Int = 0", "f()")
    found = answers(got)
    assert [found[2]["value"], found[5]["value"]] == ["1", "3"]


def test_callers_declared_before_their_callees_call_the_current_ones(tmp_path):
    chain = ["def e() -> Int = 1", "def d() -> Int = e() + 1", "def c() -> Int = d() + 1", "def b() -> Int = c() + 1",
             "def a() -> Int = b() + 1"]
    got = repl(tmp_path, *chain, *reversed(chain), "def e() -> Int = 100", "a()")
    assert answers(got)[11]["value"] == "104"


def test_a_check_problem_and_a_crash_leave_the_session_as_it_was(tmp_path):
    got = repl(tmp_path, "x = 5", "x = \"text\"", "y = 1 / (x - 5)", "x + 1")
    found = answers(got)
    assert code(found[1]) == "CHECK-TYPE-MISMATCH"
    assert found[1]["diagnostic"]["range"]["start"]["line"] == 2
    assert (found[2]["ok"], code(found[2])) == (False, "RUNTIME-DIVISION-BY-ZERO")
    assert found[2]["diagnostic"]["range"]["start"] == {"line": 3, "column": 7}
    assert found[3]["value"] == "6"


def test_a_name_changes_type_only_with_a_type_written(tmp_path):
    got = repl(tmp_path, "x = 1", 'x: String = "now"', "x")
    found = answers(got)
    assert found[1]["bound"] == {"x": "String"}
    assert (found[2]["value"], found[2]["type"]) == ('"now"', "String")


def test_an_entry_goes_on_while_it_is_open_and_an_empty_line_drops_it(tmp_path):
    got = repl(tmp_path, "def f(n: Int) -> Int", "  n * 2", "end", "f(", "", "f(4)", "## doc", "def g() -> Int = 1",
               "g()", "  1 +* 2")
    found = answers(got)
    assert found[0]["declared"] == ["f"]
    assert found[1] == {"entry": 2, "line": 4, "ok": True, "discarded": True}
    assert (found[2]["value"], found[2]["line"]) == ("8", 5)
    assert (found[3]["declared"], found[3]["line"]) == (["g"], 6)
    assert found[4]["value"] == "1"
    assert (code(found[5]), start(found[5])) == ("PARSE-UNEXPECTED-TOKEN", {"line": 9, "column": 6})


def test_the_commands(tmp_path):
    (tmp_path / "lib.agc").write_text("def helper(n: Int) -> Int = n + 100\n", encoding="utf-8")
    got = repl(tmp_path, "x = 1", ":type [x]", ":load lib.agc", "helper(x)", ":type", ":nope", ":help", ":reset", "x",
               ":quit", "x")
    found = answers(got)
    assert got.code == 0
    assert found[1] == {"entry": 2, "line": 2, "ok": True, "type": "List[Int]"}
    assert found[3]["value"] == "101"
    assert [code(answer) for answer in found[4:6]] == ["REPL-USAGE", "REPL-UNKNOWN-COMMAND"]
    assert [place(answer) for answer in found[4:6]] == [(6, 1, 6, 6), (7, 1, 7, 6)]
    assert [item["command"] for item in found[6]["commands"]] == [":type EXPR", ":load FILE", ":reset", ":quit", ":help"]
    assert found[7] == {"entry": 8, "line": 9, "ok": True, "reset": True}
    assert (found[8]["entry"], found[8]["line"], code(found[8])) == (1, 1, "CHECK-UNKNOWN-NAME")
    assert len(found) == 9


def test_load_enters_a_file_with_its_private_part_and_its_imports(tmp_path):
    (tmp_path / "sub").mkdir()
    (tmp_path / "sub" / "lib.agc").write_text(LIB, encoding="utf-8")
    (tmp_path / "sub" / "main.agc").write_text(
        'import L from "lib"\n\ndef twice(n: Int) -> Int = helper(n) * 2\n\nprivate\n\n'
        "def helper(n: Int) -> Int = n + L.make().x\n", encoding="utf-8")
    (tmp_path / "sub" / "bad.agc").write_text('def one() -> Int = 1\n\ndef broken() -> Int = "s"\n', encoding="utf-8")
    got = repl(tmp_path, ":load sub/main.agc", "twice(3)", ":load sub/bad.agc", ":load sub/nope.agc", "one()")
    found = answers(got)
    assert found[0]["declared"] == ["twice", "helper"]
    assert found[1]["value"] == "8"
    assert code(found[2]) == "CHECK-TYPE-MISMATCH"
    assert (found[2]["diagnostic"]["file"], start(found[2])) == ("sub/bad.agc", {"line": 3, "column": 23})
    assert code(found[3]) == "QUERY-USAGE"
    assert code(found[4]) == "CHECK-UNKNOWN-NAME"


def test_an_imported_file_edited_on_disk_is_read_again(tmp_path):
    (tmp_path / "m.agc").write_text("def g() -> Int = 1\n", encoding="utf-8")
    session = Interactive(tmp_path)
    try:
        first = [session.ask('import M from "./m"'), session.ask("M.g()"), session.ask("def k() -> Int = M.g() + 10"),
                 session.ask("k()")]
        (tmp_path / "m.agc").write_text("\n\n\n\ndef g() -> Int = 2\n\ndef h() -> Int = g() + 1\n", encoding="utf-8")
        later = [session.ask("M.g()"), session.ask("M.h()"), session.ask("1 + 1"), session.ask("k()")]
    finally:
        assert session.close() == 0
    assert [first[1]["value"], first[3]["value"]] == ["1", "11"], first
    assert [answer.get("value") for answer in later] == ["2", "3", "2", "12"], later


def test_a_type_declared_again_the_same_drops_no_name(tmp_path):
    (tmp_path / "field.agc").write_text("struct P\n  x: Int\nend\n\nputs(p.nope)\n", encoding="utf-8")
    (tmp_path / "retype.agc").write_text("struct P\n  x: Int\nend\n\np = 5\n", encoding="utf-8")
    (tmp_path / "generic.agc").write_text("struct P[T]\n  x: T\nend\n\nputs(p.x)\n", encoding="utf-8")
    got = repl(tmp_path, "struct P\n  x: Int\nend", "p = P(x: 1)", "p = 5", ":load field.agc", ":load retype.agc",
               "p.x", ":load generic.agc", "P(x: 2).x")
    found = answers(got)
    assert [code(answer) for answer in found[2:5]] == ["CHECK-TYPE-MISMATCH", "CHECK-UNKNOWN-FIELD",
                                                       "CHECK-TYPE-MISMATCH"]
    assert found[5]["value"] == "1"
    assert code(found[6]) == "CHECK-UNKNOWN-NAME"
    assert found[7]["value"] == "2"


def test_load_takes_an_import_the_session_has_by_its_file(tmp_path):
    (tmp_path / "lib").mkdir()
    (tmp_path / "sub").mkdir()
    (tmp_path / "lib" / "m.agc").write_text(LIB, encoding="utf-8")
    (tmp_path / "sub" / "s.agc").write_text(
        'import M from "../lib/m"\n\ndef twice() -> Int = M.make().x * 2\n\n'
        "def words() -> String\n  <<~TEXT\n    private\n    two\n  TEXT\nend\n", encoding="utf-8")
    got = repl(tmp_path, 'import M from "./lib/m"', ":load sub/s.agc", "twice() + M.make().x", "words()",
               ":load sub/nope.agc")
    found = answers(got)
    assert found[1]["declared"] == ["twice", "words"]
    assert (found[2]["value"], found[3]["value"]) == ("3", '"private\\ntwo\\n"')
    plain = repl(tmp_path, ":load sub/nope.agc", json_style=False)
    assert "error[QUERY-USAGE]" in plain.stderr and "|" not in plain.stderr and "help" not in plain.stderr


def test_a_session_whose_child_ends_answers_the_entry(tmp_path):
    entries = "x = 1\nwhile true\nend\nx\n"
    got = run([*cli(), "--max-steps", "100000", "repl", "--json"], stdin=entries, cwd=tmp_path)
    found = answers(got)
    assert got.code == 1
    assert (code(found[1]), found[1]["entry"], found[1]["line"]) == ("REPL-SESSION-LOST", 2, 2)
    assert (found[1]["cause"]["code"], found[1]["cause"]["range"]["start"]["line"]) == ("RUNTIME-STEP-LIMIT", 2)
    assert len(found) == 2
    plain = run([*cli(), "--max-steps", "100000", "repl"], stdin=entries, cwd=tmp_path)
    assert plain.code == 1
    assert "error[RUNTIME-STEP-LIMIT]" in plain.stderr and "error[REPL-SESSION-LOST]" in plain.stderr
    for text in (got.stdout + got.stderr, plain.stdout + plain.stderr):
        assert "repl_entry" not in text and "serve" not in text


def test_a_session_nests_calls_as_deep_as_max_depth_says(tmp_path):
    entries = "def down(n: Int) -> Int\n  return 0 if n == 0\n  1 + down(n - 1)\nend\ndown(20000)\n"
    got = run([*cli(), "repl", "--json"], stdin=entries, cwd=tmp_path)
    assert code(answers(got)[1]) == "RUNTIME-STACK-OVERFLOW", got
    got = run([*cli(), "--max-depth", "50000", "repl", "--json"], stdin=entries, cwd=tmp_path)
    assert answers(got)[1]["value"] == "20000", got


def test_an_entry_takes_the_names_it_names(tmp_path):
    got = repl(tmp_path, "n = 1", 's = "a"', "if true\n  n += 1\nend", '"#{s}-#{n}"', "f = ->(k: Int) { k + n }",
               "[1].map(f).first", "def g() -> Int = 3", "n")
    found = answers(got)
    assert [answer["ok"] for answer in found] == [True] * 8
    assert (found[3]["value"], found[5]["value"], found[7]["value"]) == ('"a-2"', "3", "2")


def test_names_the_session_writes_are_refused(tmp_path):
    got = repl(tmp_path, "repl_shown_ = 1", "[1,\n  ReplEntry3]", "def repl_entry_1() -> Int = 1")
    found = answers(got)
    assert [code(answer) for answer in found] == ["REPL-RESERVED-NAME"] * 3
    assert [place(answer) for answer in found] == [(1, 1, 1, 12), (3, 3, 3, 13), (4, 5, 4, 17)]


def test_every_answer_has_its_entry_and_line_and_hides_the_code_around_the_entry(tmp_path):
    (tmp_path / "run.agc").write_text("z = 2\nxs[9]\n", encoding="utf-8")
    got = repl(tmp_path, "xs = [1]", "xs[5]", ":load run.agc", "def f(n: Int) -> Int = n / 0", "f(1)",
               "Task.cancel(Task.current)", "z")
    found = answers(got)
    assert [(answer["entry"], answer["line"]) for answer in found] == [(1, 1), (2, 2), (3, 3), (4, 6), (5, 7), (6, 8),
                                                                       (7, 9)]
    assert (found[2]["ok"], found[2]["bound"], code(found[2])) == (False, {}, "RUNTIME-INDEX-OUT-OF-RANGE")
    assert [frame["function"] for frame in found[4]["diagnostic"]["stack"]] == ["f"]
    assert (code(found[5]), code(found[6])) == ("RUNTIME-TASK-CANCELLED", "CHECK-UNKNOWN-NAME")
    assert "repl_entry" not in got.stdout and "serve" not in got.stdout
    plain = repl(tmp_path, "xs = [1]", "xs[5]", "def f(n: Int) -> Int = n / 0", "f(1)", "f(", json_style=False)
    assert "repl_entry" not in plain.stderr and "serve" not in plain.stderr
    assert "f at (repl):3:" in plain.stderr


def test_a_type_declared_again_drops_every_name_that_holds_it(tmp_path):
    got = repl(tmp_path, "struct P\n  x: Int\nend", "struct Q\n  p: P\nend", "enum E\n  A\nend",
               "struct S\n  e: E\nend", "q = Q(p: P(x: 7))", "s = S(e: E.A)", "n = 1", "struct  P\n  x:   Int\nend",
               "struct P\n  s: String\n  x: Int\nend", "enum E\n  A\n  B\nend", "q", 'Q(p: P(s: "a", x: n)).p.x',
               "S(e: E.B)")
    found = answers(got)
    assert [answer["dropped"] for answer in found[7:10]] == [[], ["q"], ["s"]]
    assert code(found[10]) == "CHECK-UNKNOWN-NAME"
    assert (found[11]["value"], found[12]["value"]) == ("1", "S(e: E.B)")


def test_a_type_of_an_imported_file_is_its_own(tmp_path):
    (tmp_path / "lib.agc").write_text(LIB, encoding="utf-8")
    got = repl(tmp_path, 'import M from "lib"', "a = M.make()", "struct P\n  y: String\nend", "a.x",
               "b = M.secret()", "M.secret()", "b")
    found = answers(got)
    assert found[2]["dropped"] == []
    assert found[3]["value"] == "1"
    assert (found[4]["ok"], found[4]["bound"], found[4]["skipped"]) == (True, {}, ["b"])
    assert found[5]["value"] == "Secret(v: 2)"
    assert code(found[6]) == "CHECK-UNKNOWN-NAME"


def test_json_decode_builds_the_current_type_of_a_name(tmp_path):
    got = repl(tmp_path, "struct P\n  x: Int\nend", "p = P(x: 1)", 'p == JSON.decode("{\\"x\\": 1}", P).unwrap!',
               "struct P\n  x: Int\n  y: Int = 3\nend", 'JSON.decode("{\\"x\\": 1}", P).unwrap!',
               "struct Box[T]\n  v: T\nend", 'JSON.decode("{\\"v\\": {\\"x\\": 4}}", Box[P]).unwrap!',
               "struct Box[T]\n  w: T\nend", 'JSON.decode("{\\"w\\": 2}", Box[Int]).unwrap!',
               "enum P\n  A\nend")
    found = answers(got)
    assert [found[index]["value"] for index in (2, 4, 6, 8)] == ["true", "P(x: 1, y: 3)", "Box(v: P(x: 4, y: 3))",
                                                                 "Box(w: 2)"]
    assert found[3]["dropped"] == ["p"]
    assert (code(found[9]), start(found[9])) == ("REPL-KIND-CHANGE", {"line": 19, "column": 1})


def test_enum_parse_names_the_cases_of_its_enum(tmp_path):
    got = repl(tmp_path, "enum C\n  G\n  H\nend", 'C.parse("H")', "enum D\n  X\n  Y\nend", 'D.parse("Y")',
               'C.parse("H")', 'def d_of(s: String) -> Result[D] = D.parse(s)', 'd_of("X")', 'D.parse("Q").ok?',
               "enum D\n  V\n  W\nend", 'd_of("W")')
    found = answers(got)
    assert [found[index]["value"] for index in (1, 3, 4, 6, 7, 9)] == ["ok(C.H)", "ok(D.Y)", "ok(C.H)", "ok(D.X)",
                                                                       "false", "ok(D.W)"]


C_PEER = """\
extern "LIBRARY"
  struct PeerPair
    x: C.Int32
    y: C.Int32
  end

  struct PeerMixed
    n: C.Int32
    x: C.Double
  end

  struct PeerNested
    at: PeerPair
    mixed: PeerMixed
    flag: C.Bool
  end

  def peer_pair_make(x: C.Int32, y: C.Int32) -> PeerPair
  def peer_pair_swap(p: PeerPair) -> PeerPair
  def peer_nested_make(k: C.Int32) -> PeerNested
  compute def peer_nested_bump(v: PeerNested) -> PeerNested
end

def swapped(x: Int, y: Int) -> String = peer_pair_swap(peer_pair_make(x, y)).inspect

def bumped(k: Int) -> String = peer_nested_bump(peer_nested_make(k)).inspect

def sizes() -> String = "#{Native.size_of(PeerPair)} #{Native.size_of(PeerNested)}"
"""


@pytest.fixture(scope="module")
def peer(tmp_path_factory):
    return shared_library(tmp_path_factory, "peer", *(["-lws2_32"] if WINDOWS else ["-pthread"]))


@NATIVE_CALLS
def test_c_structs_by_value_keep_their_numbers_in_the_session(tmp_path, peer):
    (tmp_path / "peer.agc").write_text(C_PEER.replace("LIBRARY", literal(peer)), encoding="utf-8")
    text = '"{0:ii} compute {S1=x} {E2=y}"'
    got = repl(tmp_path, 'import P from "peer"', "P.swapped(1, 2)", "P.sizes()", "struct A\n  x: Int\n  y: Int\nend",
               "enum K\n  P\n  Q\nend", "P.swapped(3, 4)", "P.bumped(10)", "P.sizes()", f"s = {text}", "s")
    found = answers(got)
    assert all(answer["ok"] for answer in found), got.stdout
    bumped = '"PeerNested(at: PeerPair(x: 11, y: 12), mixed: PeerMixed(n: 13, x: 10.0), flag: false)"'
    assert [found[index]["value"] for index in (1, 2, 5, 6, 7)] == [
        '"PeerPair(x: 2, y: 1)"', '"8 32"', '"PeerPair(x: 4, y: 3)"', bumped, '"8 32"']
    assert found[9]["value"] == text


@pytest.fixture(scope="module")
def module_demo(tmp_path_factory):
    return shared_library(tmp_path_factory, "module_demo",
                          *(["-Wl,-z,defs"] if TARGET_OS == "linux" else []))


MODULE_TYPES = """\
struct Point
  x: Int
  y: Int
end

enum Shape
  Dot
  Circle(Int)
  Rect(Point, Point)
end

extern module "LIBRARY"
  def flip(point: Point) -> Point
  def grow(shape: Shape, n: Int) -> Shape
end

def flipped() -> String = flip(Point(x: 1, y: 2)).inspect

def grown(n: Int) -> String = grow(Shape.Circle(2), n).inspect
"""


@NATIVE_CALLS
def test_structs_and_enums_of_a_native_module_keep_their_numbers_in_the_session(tmp_path, module_demo):
    (tmp_path / "shapes.agc").write_text(MODULE_TYPES.replace("LIBRARY", literal(module_demo)), encoding="utf-8")
    got = repl(tmp_path, 'import S from "shapes"', "S.flipped()", "struct A\n  x: Int\nend", "enum K\n  P\nend",
               "S.flipped()", "S.grown(3)")
    found = answers(got)
    assert all(answer["ok"] for answer in found), got.stdout
    assert [found[index]["value"] for index in (1, 4, 5)] == ['"Point(x: 2, y: 1)"', '"Point(x: 2, y: 1)"',
                                                              '"Shape.Rect(Point(x: 0, y: 0), Point(x: 3, y: 3))"']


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
    (tmp_path / "old.agc").write_text(OLD_TYPES, encoding="utf-8")
    (tmp_path / "new.agc").write_text(NEW_TYPES, encoding="utf-8")
    got = repl(tmp_path, ":load old.agc", "ch: Channel[Int] = Channel.new(1)",
               f"t = Task.spawn do\n  ch.recv(10000).unwrap!\n  {DECODES}\nend", ":load new.agc",
               "ch.send(1, 10000).unwrap!", "Task.await(t)", DECODES, "JSON.schema(P).to_s.include?(\"label\")")
    found = answers(got)
    assert got.code == 0, got.stderr
    assert [answer["ok"] for answer in found] == [True] * 8
    assert found[5]["value"] == '"P(x: 5) E.B Box(v: 1)"'
    assert found[6]["value"] == '"P(x: 5, label: \\"new\\") E.B Box(v: 1, w: 7)"'
    assert found[7]["value"] == "true"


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
    found = answers(repl(tmp_path, *DECLARATIONS, *lines))
    shown = [answer["value"] for answer in found[len(DECLARATIONS):] if "value" in answer]
    body = [f"  {name} = {value}" if name else f"  puts(({value}).inspect)" for name, value in STEPS]
    source = tmp_path / "whole.agc"
    source.write_text("\n\n".join(DECLARATIONS) + "\n\ndef main() -> Void\n" + "\n".join(body) + "\nend\n",
                      encoding="utf-8")
    whole = run([*cli(), str(source)], cwd=tmp_path)
    assert whole.code == 0, whole.stderr
    assert shown == whole.stdout.splitlines()
    assert len(shown) == 6


def test_an_exit_between_entries_is_the_answer_of_the_next(tmp_path):
    session = Interactive(tmp_path)
    try:
        assert session.ask("t = Task.spawn do\n  Task.sleep(100)\n  System.exit(5)\nend")["ok"]
        for tries in range(100):
            found = session.ask("1")
            if "exited" in found:
                break
            time.sleep(0.05)
        assert found == {"entry": tries + 2, "exited": 5, "line": tries + 5, "ok": True}
    finally:
        assert session.close() == 5


def test_an_unknown_name_is_checked_with_every_name(tmp_path):
    got = repl(tmp_path, "total = 1", "totl + 1")
    assert '"total"' in answers(got)[1]["diagnostic"]["help"]


def test_a_statement_takes_the_lines_of_its_heredocs(tmp_path):
    (tmp_path / "doc.agc").write_text("w = <<~TEXT\n  three\n  TEXT  \n  four\nTEXT\n", encoding="utf-8")
    got = repl(tmp_path, "t = <<~TEXT\n  one\n  two\nTEXT", "u = [<<~A, <<~B]\n  a\n  b\nA\n  c\n  d\nB",
               ":load doc.agc", "t + u[1] + w")
    found = answers(got)
    assert [answer["ok"] for answer in found] == [True] * 4
    assert (found[1]["line"], found[2]["line"], found[3]["line"]) == (5, 12, 18)
    assert found[3]["value"] == '"one\\ntwo\\nc\\nd\\nthree\\nTEXT  \\nfour\\n"'


def test_the_exit_status(tmp_path):
    got = repl(tmp_path, "x = 1", "System.exit(3)", "x")
    assert got.code == 3
    assert answers(got)[1:] == [{"entry": 2, "exited": 3, "line": 2, "ok": True}]
    quiet = repl(tmp_path, "System.exit(0)", "1", json_style=False)
    assert (quiet.code, quiet.stdout, quiet.stderr) == (0, "", "")
    got = repl(tmp_path, "def f() -> Int")
    assert (got.code, code(answers(got)[0])) == (1, "REPL-INCOMPLETE")


def test_the_plain_form(tmp_path):
    got = repl(tmp_path, "x = 2", "x * 21", 'puts("hi")', "x.nope", json_style=False)
    assert got.stdout == "=> 42 : Int\nhi\n"
    assert "(repl):4:1 error[CHECK-UNKNOWN-METHOD]" in got.stderr


def traced_session(tmp_path, entries):
    """The work of a piped session of ENTRIES bindings."""
    work, loads, found = traced(tmp_path / f"trace-{entries}", [f"x{k} = {k}" for k in range(entries)])
    assert [answer["ok"] for answer in found] == [True] * entries
    return work, loads


def traced(folder, lines):
    """The work of a piped session of LINES, from the trace (AGENTICA_VM_TRACE): the steps and builtin cost of the front
    end's turns, the bytes of each program the child loads after its first, and the answers."""
    folder.mkdir(parents=True)
    env = vm_environment({"AGENTICA_VM_TRACE": "sched,loader", "AGENTICA_VM_TRACE_FILE": folder / "{pid}.log"})
    got = run([*cli(), "repl", "--json"], stdin="".join(line + "\n" for line in lines), cwd=folder, env=env)
    assert got.code == 0, got.stderr
    traces = [path.read_text(encoding="utf-8") for path in folder.iterdir()]
    assert len(traces) == 2
    loads = [[int(size) for size in re.findall(r" loader file bytes=(\d+)", trace)] for trace in traces]
    assert all(loads), "a trace of the session is empty or cut: it has no loader line"
    # The front end's first program is the whole compiler; the child's is the session's small start program.
    front = max(range(len(traces)), key=lambda k: loads[k][0])
    turns = re.findall(r" sched turn task=\d+ steps=(\d+) cost=(\d+)", traces[front])
    return sum(int(steps) + int(cost) for steps, cost in turns), loads[1 - front][1:], answers(got)


def test_a_failed_entry_costs_one_more_check_however_many_names_have_a_written_type(tmp_path):
    if b"trace off" in subprocess.run([*cli(), "--version"], stdout=subprocess.PIPE, timeout=60).stdout:
        skip(SKIP_BUILD, "the CLI was built with TRACE=0")
    costs = []
    long = "def long() -> Void\n" + "".join(f"  puts({k})\n" for k in range(200)) + "end"
    for form in ("v{0} = {1}{2}{3}", "v{0}: {4}Int{3} = {1}{2}{3}"):
        names = [form.format(k, "[" * k, k, "]" * k, "List[" * k) for k in range(20)] + [long]
        failing = f"nope({', '.join(f'v{k}' for k in range(20))})"
        folder = tmp_path / str(len(costs))
        before, _, _ = traced(folder / "before", names)
        after, _, found = traced(folder / "after", [*names, failing])
        assert code(found[-1]) == UNKNOWN
        costs.append(after - before)
    # The second is 1.9 times the first. With a check for each name it was 13 times.
    assert costs[1] < 3 * costs[0]


def test_a_type_written_over_several_lines_takes_one_line_of_the_session(tmp_path):
    found = answers(repl(tmp_path, 'm: Map[ # of names, "]"\n  String,\n  Int # each\n] = {"a": 1}', "i: Int = m",
                         "m", "if true\n  1\n  m.nope\nend"))
    assert (code(found[1]), found[2]["type"]) == ("CHECK-TYPE-MISMATCH", "Map[String, Int]")
    assert (code(found[3]), start(found[3])) == ("CHECK-UNKNOWN-METHOD", {"line": 9, "column": 3})


def test_a_session_starts_under_the_profile_trace(tmp_path):
    if b"trace off" in subprocess.run([*cli(), "--version"], stdout=subprocess.PIPE, timeout=60).stdout:
        skip(SKIP_BUILD, "the CLI was built with TRACE=0")
    env = vm_environment({"AGENTICA_VM_TRACE": "profile", "AGENTICA_VM_TRACE_FILE": tmp_path / "{pid}.log"})
    got = run([*cli(), "repl", "--json"], stdin="x = 1\nx + 1\n", cwd=tmp_path, env=env)
    assert got.code == 0, got.stderr
    found = answers(got)
    assert [answer["ok"] for answer in found] == [True, True]
    assert found[1]["value"] == "2"
    traces = [path.read_text(encoding="utf-8") for path in tmp_path.glob("*.log")]
    assert len(traces) == 2
    assert sorted(" profile total " in trace for trace in traces) == [False, True]
    assert sorted("session ignores profile" in trace for trace in traces) == [False, True]


@pytest.mark.slow
def test_the_cost_of_an_entry_does_not_grow_with_the_session(tmp_path):
    if b"trace off" in subprocess.run([*cli(), "--version"], stdout=subprocess.PIPE, timeout=60).stdout:
        skip(SKIP_BUILD, "the CLI was built with TRACE=0")
    # Each entry binds a name. The counts are the same on every run, whatever the load of the machine: the second 400
    # entries cost the front end 1.05 times the first 400, and each file the child loads stays near 480 bytes. An entry
    # that compiled and wrote the whole session again took 25 times longer at the end, and a child that loaded the
    # whole program again loaded a file that grew with each entry.
    start, _ = traced_session(tmp_path, 0)
    half, _ = traced_session(tmp_path, 400)
    whole, loads = traced_session(tmp_path, 800)
    assert whole - half < 1.25 * (half - start)
    assert len(loads) == 800 and max(loads[-50:]) < 1.5 * max(loads[:50])


def test_a_builtin_record_that_only_a_later_entry_uses_is_built(tmp_path):
    # The VM finds the structs of the Time records again when a later entry grows the program (vm/session.c).
    got = repl(tmp_path, "x = 1", "d = Time.Date.new(2024, 2, 29).unwrap!", "d.day")
    found = answers(got)
    assert got.code == 0, got.stderr
    assert [answer["ok"] for answer in found] == [True] * 3
    assert found[2]["value"] == "29"
