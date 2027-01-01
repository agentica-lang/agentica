"""`agentica lint` through the product CLI (issue #970): the style-guide suggestions, one rule per LINT- code. The cases
read the JSON form and assert codes, spans and exit statuses, never message text; one case reads the text form. A lint
suggestion is not an error, so every run exits 0 unless a file does not parse, cannot be read or `--strict` is given."""
import json
import os

import pytest

from tests.agentica_test import WINDOWS, cli, run, unreadable, vm_environment, host_only
from tests.span_support import end, problem, start, where

# Every rule once. The file does not need to check: lint only parses, so `upcase_it` and `Db` need not exist.
BAD = (
    'import Db from "db"\n'
    + "".join(f'\ndef make{i}() -> Db.Value\n  return Db.Value.Text("a")\nend\n' for i in range(20))
    + '''
private

## A private declaration with a doc.
def helper(flag: Bool, text: String, n: Int, hint: Optional[String]) -> String
  out = ""
  for i in 0...3
    out = out + text
  end

  if flag == true
    out = "yes"
  end

  label = "n=" + n.to_s + "!"
  shout = text |> upcase_it()
  boxed = wrap(trim_it(pad_it(text)), "*")
  total = items.map(->(x) { x * 2 }).select(->(x) { x > 2 }).sum
  if not flag
    out = "a"
  else
    out = "b"
  end

  if n == 1
    out = "one"
  elsif n == 2
    out = "two"
  else
    out = "many"
  end

  missing = err.is_a?("io.notfound")
  hints = case hint
    some(item) -> [item]
    none -> []
  end
  return out
end
''')

# The good form of each rule, and the near misses that must stay quiet: a pipe of two steps, a String built outside a
# loop, a List grown in a loop, a `+` of two Strings with no to_s, two branches, a doc on public code, a qualified name
# used a few times, two nested calls, a nest that is not in first position, nests whose outer calls are builtins or
# methods of a constant, and method chains of two steps, of blocks in braces, or whose names after the lambda may be
# fields.
GOOD = """import Db from "db"

## Returns the label of the count.
def label(flag: Bool, text: String, n: Int) -> String
  parts: List[String] = []
  for i in 0...3
    parts = parts.push(text)
    n = n + 1
  end

  joined = parts.join("")
  greeting = "hello " + text
  note = "n=#{n}"
  shout = (
    text
    |> upcase_it()
    |> upcase_it()
  )

  if flag
    joined = "yes"
  elsif n == 1
    joined = "one"
  else
    joined = "many"
  end

  case n
    1 -> joined = "one"
    2 -> joined = "two"
    _ -> joined = "many"
  end

  if flag
    joined = "a"
  else
    joined = "b"
  end

  value = Db.Value.Text("a")
  twice = wrap(trim_it(text), "*")
  later = wrap(text, trim_it(pad_it(text)))
  methods = String.upcase(String.strip(pad_it(text)))
  builtins = puts(ok(pad_it(text)))
  rows = ROWS.concat(MORE.concat(pad_it(text)))
  total = (
    items
    |> map(->(x) { x * 2 })
    |> select(->(x) { x > 2 })
    |> sum()
  )
  pair = items.map(->(x) { x * 2 }).sum
  braces = items.map { |x| x * 2 }.select { |x| x > 2 }.sum
  fields = items.map(->(x) { x * 2 }).first.size
  return "#{joined}#{greeting}#{note}#{shout}"
end

private

# Near misses: a String made fresh in the body of a loop, `if not` with no else, and a Bool compared with a name.
def near_misses(flag: Bool, done: Bool, text: String) -> Int
  total = ""
  for i in 0...3
    fresh = ""
    fresh = fresh + text
    total = total.concat(fresh)
  end

  if not flag
    total = "a"
  end

  if not flag
    total = "a"
  elsif done
    total = "c"
  else
    total = "b"
  end

  if flag == done
    total = "b"
  end

  return total.length
end

# A note that is not a doc.
def helper() -> Int
  return 1
end
"""


def lint(*words, cwd=None):
    return run(cli() + ["lint", *words], env=vm_environment(), cwd=cwd)


def lint_json(*words, cwd=None):
    return run(cli() + ["--json", "lint", *words], env=vm_environment(), cwd=cwd)


def report(result, status):
    """The JSON document of a run, after its exit status and empty stderr."""
    assert (result.code, result.stderr) == (status, "")
    return json.loads(result.stdout)


def suggested(path, text):
    """code -> the start (line, column) of each of its suggestions, for the file `path` holding `text`."""
    return suggested_many(path.parent, {path.name: text})[path.name]


def in_block(text):
    """TEXT with all but its imports inside a module block: one line down and two columns to the right."""
    lines = text.splitlines()
    top = next(index for index, line in enumerate(lines) if line and not line.startswith("import "))
    body = ["  " + line if line else line for line in lines[top:]]
    return "\n".join([*lines[:top], "module Block", *body, "end"]) + "\n"


def suggested_many(folder, texts):
    """suggested() for each file name -> text of TEXTS, written in FOLDER and linted by one call. Each text without an
    extern block, which a module block cannot hold, is also linted inside a module block: it must say the same there."""
    blocks = {"block_" + name: in_block(text) for name, text in texts.items() if "\nextern " not in text}
    for name, text in {**texts, **blocks}.items():
        (folder / name).write_text(text, encoding="utf-8")
    document = report(lint_json(*texts, *blocks, cwd=folder), 0)
    told = {entry["file"]: entry.get("suggestions", []) for entry in document["files"]}
    assert sorted(told) == sorted([*texts, *blocks])
    found = {}
    for name in texts:
        codes = found.setdefault(name, {})
        for suggestion in told[name]:
            assert suggestion["file"] == name
            codes.setdefault(suggestion["code"], []).append(start(suggestion))
        if "block_" + name in told:
            # A span that ends with its line stops at column 1 of the next one.
            moved = [(s["code"], s["message"], s["help"],
                      *((line + 1, column + 2 if column > 1 else 1) for line, column in (start(s), end(s))))
                     for s in told[name]]
            assert [(s["code"], s["message"], s["help"], start(s), end(s)) for s in told["block_" + name]] == moved
    return found


def test_every_rule_reports_its_code_at_its_place_in_source_order_with_a_span(tmp_path):
    (tmp_path / "bad.agc").write_text(BAD, encoding="utf-8")
    document = report(lint_json("bad.agc", cwd=tmp_path), 0)
    suggestions = document["files"][0]["suggestions"]
    places = [start(suggestion) for suggestion in suggestions]
    assert places == sorted(places)
    assert all(start(suggestion) < end(suggestion) for suggestion in suggestions)
    assert (document["ok"], document["checked"], document["suggestions"]) == (False, 1, len(suggestions))
    found = {}
    for suggestion in suggestions:
        assert suggestion["file"] == "bad.agc"
        found.setdefault(suggestion["code"], []).append(start(suggestion))
    assert found == {
        "LINT-PRIVATE-DOC": [where(BAD, "helper")],
        "LINT-STRING-APPEND-IN-LOOP": [where(BAD, "out = out + text")],
        "LINT-BOOL-COMPARE": [where(BAD, "flag == true")],
        "LINT-TO-S-CONCAT": [where(BAD, '"n=" + n.to_s')],
        "LINT-SINGLE-PIPE": [where(BAD, "upcase_it()")],
        "LINT-NESTED-CALL": [where(BAD, "wrap(trim_it")],
        "LINT-LAMBDA-CHAIN": [where(BAD, "items.map")],
        "LINT-NEGATED-ELSE": [where(BAD, "not flag")],
        "LINT-IF-CHAIN": [where(BAD, "n == 1")],
        "LINT-REPEATED-QUALIFIED-NAME": [where(BAD, "Db.Value", nth=2)],
        "LINT-ERROR-KIND": [where(BAD, '"io.notfound"')],
        "LINT-OPTIONAL-TO-A": [where(BAD, "case hint")],
    }


def test_a_local_enum_variant_is_not_a_qualified_name_to_import(tmp_path):
    local = "import Db from \"db\"\n\nenum Answer\n  SignedOut\nend\n\ndef f() -> Answer\n" + "  Answer.SignedOut\n" * 25 + "end\n"
    assert suggested(tmp_path / "local.agc", local) == {}
    imported = local.replace("Answer.SignedOut", "Db.Value", 25)
    found = suggested(tmp_path / "imported.agc", imported)
    assert found == {"LINT-REPEATED-QUALIFIED-NAME": [where(imported, "Db.Value", nth=1)]}


def test_a_qualified_name_counts_from_twenty_mentions(tmp_path):
    def text(count):
        return 'import Db from "db"\n\ndef f() -> Int\n' + "  Db.Value.Null\n" * count + "  return 1\nend\n"

    assert suggested(tmp_path / "nineteen.agc", text(19)) == {}
    twenty = text(20)
    assert suggested(tmp_path / "twenty.agc", twenty) == {"LINT-REPEATED-QUALIFIED-NAME": [where(twenty, "Db.Value")]}


def test_a_type_of_a_module_block_of_an_imported_file_cannot_be_imported_by_name(tmp_path):
    source = 'import Db from "db"\n\ndef f() -> Int\n' + "  Db.Inner.Msg.Get\n" * 20 + "  1\nend\n"
    assert suggested(tmp_path / "inner.agc", source) == {}


def test_no_import_by_name_is_suggested_when_the_file_has_the_name_and_a_bound_type_keeps_its_help(tmp_path):
    def helps(head, kind="Mine"):
        source = (f'import Db from "db"\n{head}\nmodule A\n  enum {kind}\n    None\n  end\n\n  def f() -> Int\n'
                  + "    Db.Value.Null\n" * 20 + "    1\n  end\nend\n")
        (tmp_path / "own.agc").write_text(source, encoding="utf-8")
        told = report(lint_json("own.agc", cwd=tmp_path), 0)["files"][0]["suggestions"]
        return [s["help"].split(" from ")[0] for s in told]

    assert helps("") == ["import it by name: `import {Value}"]
    for head in ["\nenum Value\n  None\nend\n", 'import {Value} from "other"\n', 'import {Item as Value} from "db"\n',
                 'import Value from "other"\n']:
        assert helps(head) == [], head
    assert helps('import {Value} from "db"\n') == ["`Value` is already imported"]
    assert helps('import {Value as V} from "db"\n', kind="Value") == ["`V` is already imported"]


def test_the_help_of_a_name_that_is_imported_already_is_not_the_import_line(tmp_path):
    body = "def f() -> Int\n" + "  Db.Value.Null\n" * 20 + "  return 1\nend\n"
    helps = {}
    for name, header in {"plain": 'import Db from "db"\n', "both": 'import Db from "db"\nimport {Value} from "db"\n'}.items():
        path = tmp_path / f"{name}.agc"
        path.write_text(header + "\n" + body, encoding="utf-8")
        found = report(lint_json(path.name, cwd=tmp_path), 0)["files"][0]["suggestions"]
        helps[name] = [suggestion["help"] for suggestion in found if suggestion["code"] == "LINT-REPEATED-QUALIFIED-NAME"]

    assert len(helps["plain"]) == len(helps["both"]) == 1 and helps["plain"] != helps["both"]


def test_the_good_form_of_each_rule_is_quiet(tmp_path):
    (tmp_path / "good.agc").write_text(GOOD, encoding="utf-8")
    document = report(lint_json("good.agc", cwd=tmp_path), 0)
    assert document["files"][0].get("suggestions", []) == []
    assert (document["ok"], document["suggestions"], document["files"][0]["ok"]) == (True, 0, True)


def test_every_rule_says_the_same_inside_a_module_block(tmp_path):
    docs = PRIVATE_DOCS[:PRIVATE_DOCS.index("\nextern ")]
    found = suggested_many(tmp_path, {"bad.agc": BAD, "good.agc": GOOD, "docs.agc": docs})
    assert (len(found["bad.agc"]), found["good.agc"], list(found["docs.agc"])) == (12, {}, ["LINT-PRIVATE-DOC"])


BLOCKS = """import {other} from "other"

module A
  def own(n: Int) -> Int = n

  def select(n: Int) -> Int = n

  def kinds(e: Error) -> Result[List[Bool]]
    return error("negative", kind: "number.negative") if e.is_a?("io.timer")

    ok([e.is_a?("number.small")])
  end

  def pipes(n: Int, xs: List[Int]) -> Int
    a = n |> own()
    b = n |> shared()
    c = n |> other()
    d = xs.map(->(x) { x }).select(->(x) { x > 0 }).sum
    A.own(A.own(shared(n)))
  end
end

private

module B
  ## A public function of a private block.
  def pipes(n: Int, xs: List[Int]) -> Int
    a = n |> own()
    xs.map(->(x) { x }).select(->(x) { x > 1 }).sum
  end

  private

  ## A private function.
  def hidden() -> Int = 1
end

host module Host
  ## A type of the host.
  def ask() -> Result[Result[Int]]
end

def shared(n: Int) -> Int = n

def last(n: Int, e: Error) -> Result[Int]
  return error("small", kind: "number.small") if e.is_a?("number.negative")

  a = n |> own()
  ok(A.own(A.own(shared(n))))
end
"""


def test_a_block_sees_the_functions_of_its_file_and_its_own_and_no_others(tmp_path):
    """`own` and `select` are functions in A only: elsewhere a piped one is a method. A kind created anywhere in the
    file is known, a function of a block is a step of a pipe, and a host module has no code to judge."""
    (tmp_path / "blocks.agc").write_text(BLOCKS, encoding="utf-8")
    told = report(lint_json("blocks.agc", cwd=tmp_path), 0)["files"][0]["suggestions"]
    method = [start(s) for s in told if "method call" in s["message"]]
    assert method == [where(BLOCKS, "own()", nth=2), where(BLOCKS, "own()", nth=3)]
    assert [(s["code"], start(s)) for s in told if start(s) not in method] == [
        ("LINT-ERROR-KIND", where(BLOCKS, '"io.timer"')),
        ("LINT-SINGLE-PIPE", where(BLOCKS, "own()")),
        ("LINT-SINGLE-PIPE", where(BLOCKS, "shared()")),
        ("LINT-SINGLE-PIPE", where(BLOCKS, "other()")),
        ("LINT-NESTED-CALL", where(BLOCKS, "A.own(A.own")),
        ("LINT-LAMBDA-CHAIN", where(BLOCKS, "xs.map", nth=2)),
        ("LINT-PRIVATE-DOC", where(BLOCKS, "hidden")),
        ("LINT-NESTED-CALL", where(BLOCKS, "A.own(A.own", nth=2)),
    ]


def test_a_qualified_name_counts_over_the_file_and_its_blocks_unless_a_block_has_that_name(tmp_path):
    def text(other):
        part = "def %s() -> Int\n" + "  Db.Value.Null\n" * 10 + "  1\nend\n"
        block = in_block(f"enum {other}\n  None\nend\n\n" + part % "f")
        return 'import Db from "db"\n\n' + block + "\n" + part % "g"

    def linted(source):
        (tmp_path / "names.agc").write_text(source, encoding="utf-8")
        told = report(lint_json("names.agc", cwd=tmp_path), 0)["files"][0]["suggestions"]
        return [(s["code"], start(s)) for s in told]

    assert linted(text("Mine")) == [("LINT-REPEATED-QUALIFIED-NAME", where(text("Mine"), "Db.Value"))]
    assert linted(text("Value")) == []


def test_a_suggestion_exits_zero_and_strict_exits_one(tmp_path):
    (tmp_path / "bad.agc").write_text(BAD, encoding="utf-8")
    (tmp_path / "good.agc").write_text(GOOD, encoding="utf-8")
    plain = lint("bad.agc", cwd=tmp_path)
    assert (plain.code, plain.stderr) == (0, "")
    lines = plain.stdout.splitlines()
    place = "bad.agc:%d:%d LINT-STRING-APPEND-IN-LOOP " % where(BAD, "out = out + text")
    at = next(index for index, line in enumerate(lines) if line.startswith(place))
    assert lines[at + 1].startswith("  help: ")
    assert plain.stdout.rstrip().endswith("in 1 of 1 file")
    assert (lint("--strict", "bad.agc", cwd=tmp_path).code, lint("bad.agc", "--strict", cwd=tmp_path).code) == (1, 1)
    assert report(lint_json("--strict", "bad.agc", cwd=tmp_path), 1)["suggestions"] > 0
    clean = lint("--strict", "good.agc", cwd=tmp_path)
    assert (clean.code, clean.stdout, clean.stderr) == (0, "lint ok: 1 file\n", "")


def test_a_folder_and_no_path_lint_every_file(tmp_path):
    (tmp_path / "src").mkdir()
    (tmp_path / "a.agc").write_text(GOOD, encoding="utf-8")
    (tmp_path / "src" / "b.agc").write_text(BAD, encoding="utf-8")
    (tmp_path / "notes.txt").write_text("not a source", encoding="utf-8")
    document = report(lint_json(cwd=tmp_path), 0)
    assert [entry["file"] for entry in document["files"]] == ["a.agc", "src/b.agc"]
    assert [entry["ok"] for entry in document["files"]] == [True, False]
    assert report(lint_json("src", cwd=tmp_path), 0)["checked"] == 1


GROWN = "struct P\n  x: Int\n  y: Int\nend\n\ndef f(text: String) -> String\n{body}\n  return text\nend\n"


GROWN_CASES = [
        ("fresh_in_the_only_loop", '  for i in 0...3\n    s = ""\n    s = s + text\n  end', None),
        ("before_the_loop", '  s = ""\n  for i in 0...3\n    s += text\n  end', "s += text"),
        (
            "fresh_in_the_outer_body",
            '  for i in 0...3\n    s = ""\n    for j in 0...3\n      s = s + text\n    end\n  end',
            "s = s + text",
        ),
        ("set_again_in_the_body", '  s = ""\n  for i in 0...3\n    s = ""\n    s = s + text\n  end', None),
        ("bound_after_the_loop", '  for i in 0...3\n    s = s + "x"\n  end\n  s = ""', None),
        ("a_parameter", '  for i in 0...3\n    text += "x"\n  end', 'text += "x"'),
        ("a_while_loop", '  s = ""\n  while s.size < 3\n    s = s + text\n  end', "s = s + text"),
        ("a_comptime_loop_is_not_a_loop", '  s = ""\n  comptime for f in P.members\n    s += f.name\n  end', None),
        (
            "a_comptime_loop_in_a_loop",
            '  s = ""\n  for i in 0...3\n    comptime for f in P.members\n      s += f.name\n    end\n  end',
            "s += f.name",
        ),
        ("a_block_starts_again", '  s = ""\n  for i in 0...3\n    text.each do |c: String|\n      s = s + c\n    end\n  end', None),
]


@pytest.fixture(scope="module")
def grown_linted(tmp_path_factory):
    return suggested_many(tmp_path_factory.mktemp("grown"),
                          {f"{name}.agc": GROWN.format(body=body) for name, body, _grown in GROWN_CASES})


@pytest.mark.parametrize("name, body, grown", GROWN_CASES)
def test_a_string_grows_in_a_loop_only_when_it_was_set_outside_that_loop(grown_linted, name, body, grown):
    source = GROWN.format(body=body)
    expected = {"LINT-STRING-APPEND-IN-LOOP": [where(source, grown)]} if grown else {}
    assert grown_linted[f"{name}.agc"] == expected


PRIVATE_DOCS = """## A doc on a public function, struct and enum.
def shown() -> Int
  return 1
end

## A doc on a public struct.
struct Pair
  x: Int
end

## A doc on a public enum.
enum Side
  Left
  Right
end

private

## A doc on a private struct.
struct Point
  x: Int
end

## A doc on a private enum.
enum Mode
  On
  Off
end

extern "demo"
  struct DemoPair
    x: C.Int32
  end
  ## A doc on a C function.
  def demo_make(x: C.Int32) -> DemoPair
end
"""


def test_a_doc_is_private_only_on_a_function_struct_or_enum_that_is_after_private_and_not_extern(tmp_path):
    found = suggested(tmp_path / "docs.agc", PRIVATE_DOCS)
    assert found == {"LINT-PRIVATE-DOC": [where(PRIVATE_DOCS, "Point"), where(PRIVATE_DOCS, "Mode")]}


def test_a_plus_chain_is_judged_once_and_a_nested_one_on_its_own(tmp_path):
    source = (
        "def f(n: Int, m: Int) -> String\n"
        '  one = "a=" + n.to_s + "!" + ("b=" + m.to_s)\n'
        '  two = (try ("c=" + m.to_s)) + "?"\n'
        "  return one + two\n"
        "end\n"
    )
    found = suggested(tmp_path / "nested.agc", source)
    assert found == {"LINT-TO-S-CONCAT": [where(source, '"a="'), where(source, '"b="'), where(source, '"c="')]}


def test_a_chain_of_the_other_kind_is_not_hidden_by_the_chain_around_it(tmp_path):
    source = (
        "def f(n: Int, a: String) -> String\n"
        '  one = ("n=" + n.to_s + "!") |> shout()\n'
        '  two = (a |> shout()) + "x"\n'
        "  return one + two\n"
        "end\n"
    )
    found = suggested(tmp_path / "other.agc", source)
    assert found == {
        "LINT-TO-S-CONCAT": [where(source, '"n="')],
        "LINT-SINGLE-PIPE": [where(source, "shout()", nth=1), where(source, "shout()", nth=2)],
    }


def test_a_nest_of_calls_is_judged_once_from_its_outer_step_and_a_nest_in_a_later_argument_on_its_own(tmp_path):
    """A step is a call of the file's own function or of a module it imports: a builtin around a nest breaks it, and
    a method of a constant or of a module's constant, or a variant of an imported module, is no step. A pipe of one
    step inside a nest is two suggestions, one for each rule."""
    source = (
        'import OP from "op"\n'
        'import Mod from "mod"\n'
        'import Domain from "domain"\n'
        "\n"
        "def f(text: String) -> String\n"
        "  one = d(c(b(a(text))))\n"
        "  two = d(text, c(b(a(text))))\n"
        "  three = d(c(text |> b() |> a()))\n"
        "  four = puts(d(c(b(text))))\n"
        "  five = OP.a(OP.b(c(text)))\n"
        "  six = Mod.LIMIT.concat(Mod.LIMIT.concat(c(text)))\n"
        "  seven = d(c(text |> b()))\n"
        "  eight = Domain.Some(Domain.Wrap(c(text)))\n"
        "  nine = ROWS.concat(ROWS.concat(c(text)))\n"
        "  return one\n"
        "end\n"
    )
    found = suggested(tmp_path / "nested_calls.agc", source)
    nests = ["d(c(b(a(", "c(b(a(text))))\n  three", "d(c(text |> b() |>", "d(c(b(text", "OP.a(", "d(c(text |> b()))"]
    assert found == {
        "LINT-NESTED-CALL": [where(source, needle) for needle in nests],
        "LINT-SINGLE-PIPE": [where(source, "b()))")],
    }


def test_the_if_chain_help_asks_for_an_underscore_arm_only_without_an_else(tmp_path):
    def help_of(tail):
        source = "def f(n: Int) -> Int\n  if n == 1\n    return 1\n  elsif n == 2\n    return 2\n" + tail + "  return 0\nend\n"
        path = tmp_path / f"chain{len(tail)}.agc"
        path.write_text(source, encoding="utf-8")
        found = report(lint_json(path.name, cwd=tmp_path), 0)["files"][0]["suggestions"]
        return [suggestion["help"] for suggestion in found if suggestion["code"] == "LINT-IF-CHAIN"]

    without = help_of("  elsif n == 3\n    return 3\n  end\n")
    with_else = help_of("  else\n    return 3\n  end\n")
    assert len(without) == len(with_else) == 1 and "`_` arm" in without[0] and "`_` arm" not in with_else[0]


def test_a_file_that_does_not_parse_is_a_diagnostic_and_the_others_still_lint(tmp_path):
    (tmp_path / "a.agc").write_text(BAD, encoding="utf-8")
    (tmp_path / "broken.agc").write_text("x = 1\n", encoding="utf-8")
    document = report(lint_json(".", cwd=tmp_path), 1)
    entries = {entry["file"]: entry for entry in document["files"]}
    assert entries["broken.agc"]["diagnostic"]["code"] == "PARSE-TOP-LEVEL-STATEMENT"
    assert entries["a.agc"]["suggestions"]
    text = lint(".", cwd=tmp_path)
    assert text.code == 1 and "PARSE-TOP-LEVEL-STATEMENT" in text.stderr and "LINT-BOOL-COMPARE" in text.stdout
    suggestions = document["suggestions"]
    assert text.stdout.splitlines()[-1] == f"lint failed: 1 of 2 files could not be parsed; {suggestions} suggestions in 1 file"


def test_the_last_line_says_that_a_file_failed(tmp_path):
    (tmp_path / "good.agc").write_text(GOOD, encoding="utf-8")
    (tmp_path / "broken.agc").write_text("x = 1\n", encoding="utf-8")
    failed = lint(".", cwd=tmp_path)
    assert (failed.code, failed.stdout) == (1, "lint failed: 1 of 2 files could not be parsed\n")
    ai = run(cli() + ["--ai", "lint", "broken.agc"], env=vm_environment(), cwd=tmp_path)
    assert ai.code == 1 and ai.stderr.startswith("broken.agc:") and "check failed: 1 error" not in ai.stderr


@host_only(hasattr(os, "geteuid") and os.geteuid() == 0, "root reads any file")
def test_an_unreadable_file_is_status_two(tmp_path):
    path = tmp_path / "locked.agc"
    path.write_text(GOOD, encoding="utf-8")
    with unreadable(path):
        document = report(lint_json("locked.agc", cwd=tmp_path), 2)
    assert document["files"][0]["diagnostic"]["code"] == "QUERY-USAGE"
    with unreadable(path):
        text = lint("locked.agc", cwd=tmp_path)
        assert (text.code, text.stdout) == (2, "lint failed: 1 of 1 file could not be read\n")
        (tmp_path / "broken.agc").write_text("x = 1\n", encoding="utf-8")
        both = lint(".", cwd=tmp_path)
    assert (both.code, both.stdout) == (2, "lint failed: 2 of 2 files could not be parsed or read\n")


@pytest.mark.parametrize("words", [["absent.agc"], ["--bogus"], ["--stdin", "a.agc"], ["empty"]])
def test_a_mistake_in_the_call_is_a_usage_error_and_lints_nothing(tmp_path, words):
    (tmp_path / "empty").mkdir()
    (tmp_path / "empty" / "readme.txt").write_text("x", encoding="utf-8")
    (tmp_path / "bad.agc").write_text(BAD, encoding="utf-8")
    assert problem(lint_json(*words, cwd=tmp_path), "QUERY-USAGE", 2)["file"] == "<arguments>"


def test_a_lambda_chain_is_judged_once_at_its_last_link_and_a_chain_in_an_argument_on_its_own(tmp_path):
    source = (
        "def f(xs: List[Int]) -> Int\n"
        "  one = xs.map(->(x) { x }).select(->(x) { x > 0 }).map(->(x) { x + 1 }).size\n"
        "  two = xs.take(xs.map(->(x) { x }).select(->(x) { x > 0 }).size).reverse.first\n"
        "  return one + two\n"
        "end\n"
    )
    found = suggested(tmp_path / "chains.agc", source)
    assert found == {"LINT-LAMBDA-CHAIN": [where(source, "xs.map"), where(source, "xs.map", nth=2)]}


def test_a_lambda_chain_after_a_field_is_judged_below_it_and_a_chain_through_a_file_function_is_not(tmp_path):
    """A name without arguments ends the part of a chain that a pipe writes, so the method calls below it are judged as
    a chain of their own; a link named as a function of the file would call that function in a pipe, so its chain is
    left alone."""
    source = (
        "def f(xs: List[Int]) -> String\n"
        "  one = xs.map(->(x) { x * 2 }).select(->(x) { x > 2 }).sum.to_s\n"
        "  return one\n"
        "end\n"
    )
    assert suggested(tmp_path / "field.agc", source) == {"LINT-LAMBDA-CHAIN": [where(source, "xs.map")]}
    clash = "def select(xs: List[Int], f: Fn[Int, Bool]) -> List[Int] = xs\n\n" + source
    assert suggested(tmp_path / "clash.agc", clash) == {}


def test_the_help_of_a_one_step_pipe_into_a_method_is_the_method_call(tmp_path):
    source = (
        "def shout(text: String) -> String = text\n\n"
        "def f(xs: List[Int], text: String) -> Bool\n"
        "  loud = text |> shout()\n"
        "  return xs |> any?(->(x) { x > 0 })\n"
        "end\n"
    )
    path = tmp_path / "single.agc"
    path.write_text(source, encoding="utf-8")
    found = report(lint_json(path.name, cwd=tmp_path), 0)["files"][0]["suggestions"]
    assert [(s["code"], start(s)) for s in found] == [
        ("LINT-SINGLE-PIPE", where(source, "shout()")),
        ("LINT-SINGLE-PIPE", where(source, "any?(")),
    ]
    assert found[0]["help"] != found[1]["help"]


def test_a_function_imported_by_name_counts_as_a_function_of_the_file(tmp_path):
    """The linker sends a piped bare name to a function the file imports by name, so lint treats it as the file's own:
    a chain through it is left alone, and a one-step pipe into it gets the plain-call help."""
    (tmp_path / "m2.agc").write_text(
        ("def select(xs: List[Int], f: Fn[Int, Bool]) -> List[Int] = xs\n\n"
         "def double(n: Int) -> Int = n * 2\n"),
        encoding="utf-8",
    )
    chain = (
        'import {select} from "m2"\n\n'
        "def f(xs: List[Int]) -> Int\n"
        "  return xs.map(->(x) { x * 2 }).select(->(x) { x > 2 }).sum\n"
        "end\n"
    )
    assert suggested(tmp_path / "chain.agc", chain) == {}
    helps = []
    for name, header, call in [("plain", "", "shout()"), ("named", '{double}', "double()"),
                               ("renamed", '{double as twice}', "twice()")]:
        source = (f'import {header} from "m2"\n\n' if header else "") + (
            "def shout(n: Int) -> Int = n\n\n"
            f"def f() -> Int\n  return 3 |> {call}\nend\n"
        )
        path = tmp_path / f"{name}.agc"
        path.write_text(source, encoding="utf-8")
        found = report(lint_json(path.name, cwd=tmp_path), 0)["files"][0]["suggestions"]
        assert [(s["code"], start(s)) for s in found] == [("LINT-SINGLE-PIPE", where(source, call))]
        helps.append(found[0]["help"])
    assert helps[0] == helps[1] == helps[2]


# Each is_a? form with its literal, and whether LINT-ERROR-KIND marks the literal: a builtin family (of a C kind or a
# std/ kind) takes the family and its kinds only; a library's family, a computed kind and the default kind are quiet.
KIND_CASES = [
    ('e.is_a?("io.notfound")', True),
    ('e.kind_of?("net.timeot")', True),
    ('Error.is_a?(e, "toml.prase")', True),
    ('e.is_a?(family: "io.notfound")', True),
    ('Error.is_a?(e, family: "io.notfound")', True),
    ('Error.is_a?(error: e, family: "io.notfound")', True),
    ('Error.is_a?("io.notfound", error: e)', True),
    ('e.is_a?(family: "io.not_found")', False),
    ('e.is_a?("error.other")', True),
    ('e.is_a?("io")', False),
    ('e.is_a?("io.not_found")', False),
    ('e.is_a?("http.too_large")', False),
    ('e.is_a?("archive.unsafe")', False),
    ('e.kind_of?("option_parser.help")', False),
    ('e.is_a?("error")', False),
    ('e.is_a?("db.constraint")', False),
    ('e.is_a?(name)', False),
    ('e.is_a?("io.#{name}")', False),
    ('e.include?("io.notfound")', False),
]


def kind_source(call):
    return f"def f(e: Error, name: String) -> Bool\n  {call}\nend\n"


@pytest.fixture(scope="module")
def kinds_linted(tmp_path_factory):
    return suggested_many(tmp_path_factory.mktemp("kinds"),
                          {f"kind{index}.agc": kind_source(call) for index, (call, _marked) in enumerate(KIND_CASES)})


@pytest.mark.parametrize(("call", "marked"), KIND_CASES)
def test_an_is_a_literal_of_a_builtin_family_must_name_one_of_its_kinds(kinds_linted, call, marked):
    index = KIND_CASES.index((call, marked))
    source = kind_source(call)
    literal = call[call.index('"'):call.rindex('"') + 1] if '"' in call else ""
    expected = {"LINT-ERROR-KIND": [where(source, literal)]} if marked else {}
    assert kinds_linted[f"kind{index}.agc"] == expected


def test_the_kind_help_is_the_nearest_kind_or_the_kinds_of_the_family(tmp_path):
    source = 'def f(e: Error) -> List[Bool]\n  [e.is_a?("io.notfound"), e.is_a?("io.zzzzzzzz")]\nend\n'
    path = tmp_path / "help.agc"
    path.write_text(source, encoding="utf-8")
    found = report(lint_json(path.name, cwd=tmp_path), 0)["files"][0]["suggestions"]
    assert [(s["code"], start(s), end(s)) for s in found] == [
        ("LINT-ERROR-KIND", where(source, '"io.notfound"'), where(source, '), e.is_a')),
        ("LINT-ERROR-KIND", where(source, '"io.zzzzzzzz"'), where(source, ')]')),
    ]
    assert found[0]["help"] != found[1]["help"]


def test_a_piped_is_a_in_a_file_that_defines_one_is_its_own_and_the_method_form_still_lints(tmp_path):
    source = (
        "def is_a?(box: Int, label: String) -> Bool = true\n\n"
        "def f(e: Error, n: Int) -> List[Bool]\n"
        '  [n |> is_a?("io.x"), e.is_a?("io.y")]\n'
        "end\n"
    )
    found = suggested(tmp_path / "own.agc", source)
    assert found["LINT-ERROR-KIND"] == [where(source, '"io.y"')]


def test_a_kind_that_the_file_creates_in_a_builtin_family_is_known(tmp_path):
    source = (
        "def f(n: Int) -> Result[Int]\n"
        '  return error("negative", kind: "number.negative") if n < 0\n\n'
        "  ok(n)\n"
        "end\n\n"
        "def g(e: Error) -> List[Bool]\n"
        '  [e.is_a?("number.negative"), e.is_a?("number.positive")]\n'
        "end\n"
    )
    assert suggested(tmp_path / "made.agc", source) == {"LINT-ERROR-KIND": [where(source, '"number.positive"')]}


OPTIONAL_HEAD = "def f(hint: Optional[Int], other: Optional[Int]) -> List[Int]\n"

# Each body of a function with its name, and the start of the case that LINT-OPTIONAL-TO-A marks, if any. A body that
# ends the function is a case as a statement; one that is assigned or returned is a case as a value.
OPTIONAL_CASES = [
    ("tail", "  case hint\n    some(v) -> [v]\n    none -> []\n  end", "case hint"),
    ("none_first", "  case hint\n    none -> []\n    some(v) -> [v]\n  end", "case hint"),
    ("other_name", "  case hint\n    some(item) -> [item]\n    none -> []\n  end", "case hint"),
    ("body_on_lines", "  case hint\n    some(v) ->\n      [v]\n    none ->\n      []\n  end", "case hint"),
    ("assigned", "  r: List[Int] = case hint\n    some(v) -> [v]\n    none -> []\n  end\n  r", "case hint"),
    ("returned", "  return case hint\n    some(v) -> [v]\n    none -> []\n  end", "case hint"),
    (
        "in_a_loop_and_a_lambda",
        "  for i in 0...3\n    xs = [1].map(->(n) {\n      case hint\n        some(v) -> [v]\n"
        "        none -> []\n      end\n    })\n  end\n  []",
        "case hint",
    ),
    ("in_an_arm", "  case other\n    some(w) ->\n      case hint\n        some(v) -> [v]\n"
                  "        none -> []\n      end\n    none -> []\n  end", "case hint"),
    ("a_call", "  case lookup(1)\n    some(v) -> [v]\n    none -> []\n  end", "case lookup"),
    ("an_operator", "  case (hint or other)\n    some(v) -> [v]\n    none -> []\n  end", "case (hint"),
    ("a_try", "  case try lookup(1)\n    some(v) -> [v]\n    none -> []\n  end", "case try"),
    ("a_function_with_an_explicit_return_elsewhere", "  return [0] if hint == some(0)\n\n  case hint\n"
                                                     "    some(v) -> [v]\n    none -> []\n  end", "case hint"),
    ("the_value_is_changed", "  case hint\n    some(v) -> [v + 1]\n    none -> []\n  end", None),
    ("a_call_on_the_value", "  case hint\n    some(v) -> [abs(v)]\n    none -> []\n  end", None),
    ("another_name", "  case hint\n    some(v) -> [other]\n    none -> []\n  end", None),
    ("two_items", "  case hint\n    some(v) -> [v, v]\n    none -> []\n  end", None),
    ("none_is_not_empty", "  case hint\n    some(v) -> [v]\n    none -> [0]\n  end", None),
    ("a_guard", "  case hint\n    some(v) if v > 0 -> [v]\n    none -> []\n  end", None),
    ("a_third_arm", "  case hint\n    some(v) if v > 0 -> [v]\n    some(v) -> [v]\n    none -> []\n  end", None),
    ("a_wildcard_for_none", "  case hint\n    some(v) -> [v]\n    _ -> []\n  end", None),
    ("the_value_is_dropped", "  case hint\n    some(_) -> []\n    none -> []\n  end", None),
    ("a_nested_pattern", "  case hint\n    some(0) -> []\n    none -> []\n  end", None),
    ("two_statements", "  case hint\n    some(v) ->\n      puts(v)\n      [v]\n    none -> []\n  end", None),
    ("an_explicit_return", "  case hint\n    some(v) -> return [v]\n    none -> return []\n  end", None),
    ("two_some_arms", "  case hint\n    some(v) -> [v]\n    some(w) -> [w]\n  end", None),
    ("two_none_arms", "  case hint\n    none -> []\n    none -> []\n  end", None),
    ("a_variant_of_your_own", "  case maybe_of(hint)\n    Maybe.Some(v) -> [v]\n    Maybe.None -> []\n  end", None),
    ("a_result", "  case try_it()\n    ok(v) -> [v]\n    error(_) -> []\n  end", None),
    ("not_a_list", "  case hint\n    some(v) -> v\n    none -> []\n  end", None),
]


@pytest.fixture(scope="module")
def optional_linted(tmp_path_factory):
    return suggested_many(tmp_path_factory.mktemp("optional"),
                          {f"{name}.agc": f"{OPTIONAL_HEAD}{body}\nend\n" for name, body, _marked in OPTIONAL_CASES})


@pytest.mark.parametrize("name, body, marked", OPTIONAL_CASES)
def test_a_case_with_the_two_arms_of_to_a_is_a_suggestion_and_any_other_case_is_quiet(optional_linted, name, body, marked):
    source = f"{OPTIONAL_HEAD}{body}\nend\n"
    expected = {"LINT-OPTIONAL-TO-A": [where(source, marked)]} if marked else {}
    assert optional_linted[f"{name}.agc"] == expected


def test_the_to_a_help_names_the_value_of_the_case_only_when_it_is_a_name(tmp_path):
    helps = {}
    for name, body, _marked in OPTIONAL_CASES:
        if name in ("tail", "a_call", "an_operator", "a_try"):
            path = tmp_path / f"{name}.agc"
            path.write_text(f"{OPTIONAL_HEAD}{body}\nend\n", encoding="utf-8")
            found = report(lint_json(path.name, cwd=tmp_path), 0)["files"][0]["suggestions"]
            helps[name] = found[0]["help"]
    assert helps["tail"] == "write `hint.to_a`"
    assert len({helps["a_call"], helps["an_operator"], helps["a_try"]}) == 1
    assert "(a or b).to_a" in helps["a_try"] and "try" in helps["a_try"]


NESTED = """struct Reply
  inner: Result[Result[Int]]
  maybe: Optional[Optional[String]]
end

type Pending = Result[Result[Int]]

def parse(text: String, hint: Optional[Optional[Int]]) -> Result[Result[Int]]
  return ok(ok(1))
end

def run(jobs: List[Result[Result[Int]]]) -> Optional[Optional[Int]]
  return none
end

private

def deep() -> Result[Result[Result[Int]]]
  return ok(ok(ok(1)))
end
"""

NOT_NESTED = """struct Box[T]
  value: T
end

def await_all(jobs: List[Task[Result[Int]]], box: Box[Result[Int]]) -> Result[Int]
  first = jobs.first
  nested = jobs[0].await
  inbox: Channel[Result[Int]] = Channel.new(1)
  local: Result[Result[Int]] = ok(ok(1))
  return nested
end

def mixed(a: Result[Optional[Int]], b: Optional[Result[Int]], c: Result[List[Result[Int]]]) -> Optional[Result[Int]]
  return none
end
"""


def test_a_written_result_in_a_result_or_optional_in_an_optional_is_a_suggestion(tmp_path):
    found = suggested(tmp_path / "nested.agc", NESTED)
    assert found == {
        "LINT-NESTED-WRAPPER": [
            where(NESTED, "Result[Result[Int]]", nth=1),
            where(NESTED, "Optional[Optional[String]]"),
            where(NESTED, "Result[Result[Int]]", nth=2),
            where(NESTED, "Optional[Optional[Int]]", nth=1),
            where(NESTED, "Result[Result[Int]]", nth=3),
            where(NESTED, "Result[Result[Int]]", nth=4),
            where(NESTED, "Optional[Optional[Int]]", nth=2),
            where(NESTED, "Result[Result[Result[Int]]]"),
        ]
    }


def test_a_nesting_that_comes_from_a_generic_or_a_local_is_quiet(tmp_path):
    assert suggested(tmp_path / "not_nested.agc", NOT_NESTED) == {}


# `lint --aot`: a function of each kind. `count` is called by `outer`, which fits, and `shared` by `main` too; `even` and
# `odd` are a circle that fits, `up` and `down` one with a single reason against it.
AOT = """struct Point
  x: Int
end

struct Line
  start: Point
end

def worth(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i * i
  end

  total
end

def fib(n: Int) -> Int
  return n if n < 2

  fib(n - 1) + fib(n - 2)
end

def count(n: Int) -> Int
  total = 0
  while total < n
    total += 3
  end

  total
end

def shared(n: Int) -> Int
  total = 0
  while total < n
    total += 5
  end

  total
end

def outer(n: Int) -> Int = count(n) + shared(n)

def nested(n: Int, line: Line) -> Int
  total = 0
  for _ in 0...n
    total += line.start.x
  end

  total
end

def takes_point(n: Int, point: Point) -> Int
  total = 0
  for _ in 0...n
    total += point.x
  end

  total
end

def raises(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i.pow(2)
  end

  total
end

def helped(n: Int) -> Int
  total = 0
  for i in 0...n
    total += squared(i)
  end

  total
end

def squared(n: Int) -> Int = n.pow(3)

def two_reasons(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i.pow(2) + "#{i}".length
  end

  total
end

def helped_twice(n: Int) -> Int
  total = 0
  for i in 0...n
    total += squared(i) + [i].size
  end

  total
end

@Native(pure)
def marked(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i
  end

  total
end

def no_loop(n: Int) -> Int = n + 1

def pausing(n: Int) -> Int
  total = 0
  while total < n
    total += 1
    if total % 1000 == 0
      Task.pass()
    end
  end

  total
end

def even(n: Int) -> Int
  return 0 if n < 1

  1 + odd(n - 1)
end

def odd(n: Int) -> Int
  return 1 if n < 1

  2 + even(n - 1)
end

def tallied(n: Int, counts: Map[Int, Int]) -> Int
  total = 0
  for i in 0...n
    total += counts.get(i, 0) + counts[i]
  end

  total
end

def chained(n: Int, counts: Map[Int, Int]) -> Int
  total = 0
  for i in 0...n
    total += counts.get(i, 0).pow(2)
  end

  total
end

def reads_then_raises(n: Int, counts: Map[Int, Int]) -> Int
  a = 0
  for i in 0...n
    a = counts.get(i, 0)
    a = 3.pow(n)
  end

  a
end

def up(n: Int) -> Int
  return n.abs if n < 1

  1 + down(n - 1)
end

def down(n: Int) -> Int
  return 1 if n < 1

  2 + up(n - 1)
end

def builds_too(n: Int, point: Point) -> Int
  total = 0
  for i in 0...n
    total += point.x + Point(x: i).x
  end

  total
end

def generic[T](xs: List[T]) -> Int
  total = 0
  for _ in xs
    total += 1
  end

  total
end

def main() -> Void
  for i in 0...3
    puts(shared(i))
  end
end
"""


def aot_places(document):
    return [(found["code"], found["range"]["start"]["line"], found["range"]["start"]["column"])
            for entry in document["files"] for found in entry["suggestions"]]


def test_aot_names_the_functions_worth_a_mark_and_those_with_one_reason_against_it(tmp_path):
    (tmp_path / "app.agc").write_text(AOT, encoding="utf-8")
    fits = [("LINT-AOT-FITS", *where(AOT, "def %s(" % name)) for name in ["worth", "fib", "shared", "outer", "pausing", "even"]]
    nearly = [("LINT-AOT-NEARLY", *where(AOT, reason)) for reason in
              ["line: Line", "point: Point", "i.pow(2)", "squared(i)", "counts: Map", "n.abs", "up(n - 1)"]]
    document = report(lint_json("--aot", "app.agc", cwd=tmp_path), 0)
    found = aot_places(document)
    assert found == sorted(fits + nearly, key=lambda place: place[1:])
    plain = lint("app.agc", "--aot", cwd=tmp_path)
    assert (plain.code, plain.stderr) == (0, "")
    lines = plain.stdout.splitlines()
    assert [line.split(" ")[:2] for line in lines[:-1]] == [["app.agc:%d:%d" % found[1:], found[0]] for found in found]
    assert lines[-1] == "lint: 13 suggestions in 1 of 1 file"
    assert lint("--aot", "--strict", "app.agc", cwd=tmp_path).code == 1


def test_a_function_that_aot_lists_compiles_once_it_is_marked(tmp_path):
    app = tmp_path / "app.agc"
    app.write_text(AOT, encoding="utf-8")
    fits = [line for code, line, _column in aot_places(report(lint_json("--aot", "app.agc", cwd=tmp_path), 0))
            if code == "LINT-AOT-FITS"]
    lines = AOT.splitlines()
    for line in sorted(fits, reverse=True):
        lines.insert(line - 1, "@Native(pure)")
    app.write_text("\n".join(lines) + "\n", encoding="utf-8")
    environment = vm_environment({"LOCALAPPDATA" if WINDOWS else "XDG_CACHE_HOME": str(tmp_path / "cache")})
    built = run(cli() + ["compile", "app.agc", "-o", "app.agcb"], cwd=tmp_path, env=environment)
    assert built.code == 0 and "AOT-UNSUPPORTED" not in built.stderr, built.stderr
    again = report(lint_json("--aot", "app.agc", cwd=tmp_path), 0)
    assert {code for code, _line, _column in aot_places(again)} == {"LINT-AOT-NEARLY"}


def test_aot_reads_a_project_and_shows_the_problem_of_a_file_that_does_not_check(tmp_path):
    loop = "  total = 0\n  while total < n\n    total += 1\n  end\n\n  total\nend\n"
    (tmp_path / "base.agc").write_text("def base(n: Int) -> Int\n" + loop, encoding="utf-8")
    uses = 'import Base from "base"\n\ndef uses(n: Int) -> Int\n  Base.base(n)\nend\n'
    (tmp_path / "uses.agc").write_text(uses, encoding="utf-8")
    broken = "def broken(n: Int) -> Int = unknown(n)\n"
    (tmp_path / "broken.agc").write_text(broken, encoding="utf-8")
    (tmp_path / "of_broken.agc").write_text('import B from "broken"\n\ndef f() -> Int = B.broken(1)\n', encoding="utf-8")
    (tmp_path / "quiet.agc").write_text("def quiet(n: Int) -> Int = n\n", encoding="utf-8")
    document = report(lint_json("--aot", cwd=tmp_path), 1)
    entries = {entry["file"]: entry for entry in document["files"]}
    assert (document["checked"], document["suggestions"]) == (5, 1)
    assert [found["code"] for found in entries["uses.agc"]["suggestions"]] == ["LINT-AOT-FITS"]
    assert entries["base.agc"]["suggestions"] == entries["quiet.agc"]["suggestions"] == []
    assert entries["broken.agc"]["diagnostic"]["code"] == entries["of_broken.agc"]["diagnostic"]["code"] == "CHECK-UNKNOWN-NAME"
    plain = lint("--aot", cwd=tmp_path)
    assert plain.code == 1 and plain.stderr.count("CHECK-UNKNOWN-NAME") == 1
    assert plain.stdout.splitlines()[-1].startswith("lint failed: 2 of 5 files could not be checked; 1 suggestion")
    assert run(cli() + ["--ai", "lint", "--aot"], env=vm_environment(), cwd=tmp_path).stderr.count("CHECK-UNKNOWN-NAME") == 1
    assert not (tmp_path / "_build").exists()
    clean = lint("--aot", "quiet.agc", cwd=tmp_path)
    assert (clean.code, clean.stdout, clean.stderr) == (0, "lint ok: 1 file\n", "")


def test_aot_asks_a_file_alone_when_its_problem_in_a_group_may_come_from_another(tmp_path):
    loop = "  total = 0\n  while total < n\n    total += 1\n  end\n\n"
    counts = f"def %s(n: Int) -> Int\n{loop}  total\nend\n"
    texts = {
        "template.agc": "def shown[T](value: T) -> Int\n  total = 0\n  comptime for field in T.members\n"
                        "    total += value[field]\n  end\n\n  total\nend\n",
        "host_a.agc": "host module Db\n  def get(n: Int) -> Int\nend\n\n" + counts % "a",
        "host_b.agc": "host module Db\n  def get(n: Int) -> Int\nend\n\n" + counts % "b",
        "marked.agc": "@Native(pure, file)\n\n" + counts % "marked",
        "a_test.agc": 'import B from "b_test"\n\ndef test_a() -> Result[Void]\n  return error("no") if B.one() != 1\n\n  ok()\nend\n',
        "b_test.agc": f"def one() -> Int = 1\n\ndef test_b() -> Result[Void]\n  n = 9\n{loop}  ok()\nend\n",
    }
    for name, kind, value in [("good", "Int", "n"), ("bad", "List[Int]", "[n]")]:
        texts[f"{name}.agc"] = (f'import Template from "template"\n\nstruct Of\n  x: {kind}\nend\n\n'
                                f"def of(n: Int) -> Int = Template.shown(Of(x: {value}))\n\n" + counts % name)
    texts["lib.agc"] = "def one() -> Int = 1\n\ndef main() -> Int = 1\n"
    texts["imports_lib.agc"] = 'import Lib from "lib"\n\n' + counts.replace("+= 1", "+= Lib.one()") % "f"
    texts["large.agc"] = counts.replace("+= 1", "+= n.pow(2)" + "".join(
        f"\n    total += (total * {i} + n) %% 7" for i in range(1000))) % "large"
    texts["outside.agc"] = 'import Base from "../base"\n\ndef f(n: Int) -> Int = Base.base(n)\n'
    (tmp_path / "base.agc").write_text("def base(n: Missing) -> Int = 1\n", encoding="utf-8")
    folder = tmp_path / "src"
    folder.mkdir()
    for name, text in texts.items():
        (folder / name).write_text(text, encoding="utf-8")
    document = report(lint_json("--aot", cwd=folder), 1)
    entries = {entry["file"]: entry for entry in document["files"]}
    assert {name: entry["diagnostic"]["code"] for name, entry in entries.items() if "diagnostic" in entry} == {
        "bad.agc": "CHECK-TYPE-MISMATCH", "lib.agc": "CHECK-MAIN", "outside.agc": "CHECK-UNKNOWN-TYPE"}
    listed = {name: [found["code"] for found in entry["suggestions"]]
              for name, entry in entries.items() if entry.get("suggestions")}
    assert listed == {name: ["LINT-AOT-FITS"] for name in ["good.agc", "host_a.agc", "host_b.agc", "imports_lib.agc"]}
