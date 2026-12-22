"""`agentica refs` through the product CLI: the references to a name, or to the name at a position, in a checked program
linked from FILE and the PATH... of the command. The cases read the JSON
form and assert kinds, spans, files, functions, the codes and the exit codes, never message text; one case reads the
text form."""
import json
import re

import pytest

from tests.agentica_test import SLOW, cli, run, vm_environment
from tests.span_support import end, problem, start, where
from tests.test_spec_type_at import (AGENTS, AGENTS_FACADE, AGENTS_NAMED, AGENTS_THROUGH, AGENTS_USER, BLOCKS, LIMITS,
                                     NAMED_LIB, NAMED_USE, TWINS, write_agents)

MODELS = """LIMIT = 10

## A user.
struct User
  name: String
  age: Int
end

struct Pet
  name: String
end

enum Shape
  Circle(Float)
  Square
end

def make(name: String) -> User
  return User(name: name, age: 3)
end

def unused() -> Int
  return LIMIT
end
"""

# The file asked about. It has no `main`. Positions are found by text with `where`, so a line added here does not move
# them. The names `i`, `note` and `count` are bound in more than one scope on purpose.
ORDERS = """import Models from "models"
import {LIMIT, make as create} from "models"

def total(user: Models.User) -> Int
  return user.age + LIMIT
end

private

def pet_name(pet: Models.Pet) -> String
  return pet.name
end

def tally(names: List[String]) -> Int
  count = 0
  for i in names
    count += 1
    puts(i)
  end
  for i in names
    puts(i)
  end
  if count > 1
    note = "many"
    puts(note)
  else
    note = "few"
    puts(note)
  end
  suffix = "!"
  loud = names.map do |name: String| name + suffix end
  return count + loud.size
end

def area(shape: Models.Shape) -> Float
  case shape
    Models.Shape.Circle(radius) -> return radius * radius
    Models.Shape.Square -> return 1.0
  end
end

def build() -> Models.User
  made = Models.make("a")
  copy = made.with(age: 5)
  _other = create("b")
  _piped = "c" |> Models.make()
  _pet = Models.Pet(name: "p")
  _shape = Models.Shape.Circle(2.0)
  _total_of = &total
  return copy
end
"""

# A third file that reaches `models` twice: through its own import and through `orders`.
REPORT = '''import Models from "models"
import Orders from "orders"

def render(user: Models.User) -> Int
  return Orders.total(user) + user.age
end
'''


def refs(position, *words, cwd, stdin=None, style="--json"):
    file, (line, column) = position
    return run(cli() + [style, "refs", *words, f"{file}:{line}:{column}"], env=vm_environment(), cwd=cwd, stdin=stdin)


def answer(position, *words, cwd, stdin=None):
    result = refs(position, *words, cwd=cwd, stdin=stdin)
    assert (result.code, result.stderr) == (0, "")
    return json.loads(result.stdout)


def ask(*words, cwd, stdin=None, style="--json"):
    """`agentica refs WORDS...` as typed: a name or a position first, then the paths."""
    return run(cli() + [style, "refs", *words], env=vm_environment(), cwd=cwd, stdin=stdin)


def told(*words, cwd, stdin=None):
    result = ask(*words, cwd=cwd, stdin=stdin)
    assert (result.code, result.stderr) == (0, "")
    return json.loads(result.stdout)


def spot(file, source, needle, inside=0, nth=1):
    """The `FILE:LINE:COL` word of a position found by text."""
    line, column = where(source, needle, inside, nth)
    return f"{file}:{line}:{column}"


def places(report):
    """The references as (file, line, column, kind, function), in the order of the answer."""
    return [(found["span"]["file"], *start(found["span"]), found["kind"], found["function"])
            for found in report["references"]]


def the_set(report):
    """What an answer says about a name, without the question: the definition and the references."""
    return report["definition"], report["builtin"], report["references"]


@pytest.fixture
def program(tmp_path):
    for name, text in (("models.agc", MODELS), ("orders.agc", ORDERS), ("report.agc", REPORT)):
        (tmp_path / name).write_text(text, encoding="utf-8")
    return tmp_path


def test_a_function_has_its_calls_and_values_through_every_way_to_name_it(program):
    report = answer(("orders.agc", where(ORDERS, "Models.make", 8)), cwd=program)
    assert (report["version"], report["command"], report["builtin"], report["skipped"]) == (1, "refs", None, [])
    definition = report["definition"]
    assert (definition["kind"], definition["name"], definition["module"], definition["exported"]) == (
        "function", "make", "models.agc", True)
    assert definition["signature"] == "make(name: String) -> User"
    assert start(definition["name_span"]) == where(MODELS, "make(name")
    # The span is the whole declaration, `export` included, as `symbol` and `outline` give it.
    assert start(definition["span"]) == where(MODELS, "def make(")
    # Through the alias (`Models.make`), through a pipe and through a name imported `as create`; the definition is not
    # one of the references, and each reference is the name alone.
    line_a, col_a = where(ORDERS, "Models.make(", 7)
    assert places(report) == [
        ("orders.agc", *where(ORDERS, "make as create"), "import", None),
        ("orders.agc", line_a, col_a, "call", "build"),
        ("orders.agc", *where(ORDERS, "create(", 0), "call", "build"),
        ("orders.agc", *where(ORDERS, "Models.make()", 7), "call", "build"),
    ]
    assert end(report["references"][2]["span"]) == (where(ORDERS, "create(", 6))
    # A `&name` is a value; the reference is the name after the `&`.
    values = answer(("orders.agc", where(ORDERS, "&total", 2)), cwd=program)
    assert places(values) == [("orders.agc", *where(ORDERS, "&total", 1), "value", "build")]


def test_the_call_of_an_fn_field_is_a_read_of_the_field(tmp_path):
    source = ("struct Counter\n  next: Fn[Int, Int]\nend\n\n"
              "def succ(n: Int) -> Int\n  return n + 1\nend\n\n"
              "def run() -> Int\n  counter = Counter(next: &succ)\n  return counter.next(counter.next(1))\nend\n")
    (tmp_path / "counter.agc").write_text(source, encoding="utf-8")
    report = answer(("counter.agc", where(source, "next: Fn")), cwd=tmp_path)
    assert (report["definition"]["kind"], report["definition"]["struct"]) == ("field", "Counter")
    assert places(report) == [
        ("counter.agc", *where(source, "next: &succ"), "construct", "run"),
        ("counter.agc", *where(source, "next(counter"), "read", "run"),
        ("counter.agc", *where(source, "next(1)"), "read", "run"),
    ]


def test_a_member_read_through_safe_navigation_is_a_read_of_the_field(tmp_path):
    source = ("struct Address\n  city: String\nend\n\nstruct User\n  address: Optional[Address]\nend\n\n"
              "def city_of(user: User) -> Optional[String]\n  return user.address&.city\nend\n")
    (tmp_path / "user.agc").write_text(source, encoding="utf-8")
    report = answer(("user.agc", where(source, "city: String")), cwd=tmp_path)
    assert (report["definition"]["kind"], report["definition"]["struct"]) == ("field", "Address")
    assert places(report) == [("user.agc", *where(source, "&.city", 2), "read", "city_of")]
    # From the use the answer is the same field.
    from_use = answer(("user.agc", where(source, "&.city", 2)), cwd=tmp_path)
    assert (from_use["definition"]["kind"], from_use["definition"]["struct"]) == ("field", "Address")


def test_a_name_that_nothing_uses_has_an_empty_list_and_exit_0(program):
    report = answer(("models.agc", where(MODELS, "unused", 2)), cwd=program)
    assert (report["definition"]["kind"], report["definition"]["name"], report["references"]) == (
        "function", "unused", [])


def test_a_struct_is_found_in_annotations_and_constructions_of_every_linked_file(program):
    report = answer(("orders.agc", where(ORDERS, "Models.User", 8)), cwd=program)
    assert (report["definition"]["kind"], report["definition"]["name"]) == ("struct", "User")
    assert places(report) == [
        ("orders.agc", *where(ORDERS, "Models.User) -> Int", 7), "type", "total"),
        ("orders.agc", *where(ORDERS, "-> Models.User\n", 10), "type", "build"),
        ("models.agc", *where(MODELS, "-> User", 3), "type", "make"),
        ("models.agc", *where(MODELS, "return User(", 7), "construct", "make"),
    ]
    # From the declaration itself the answer has the same definition, and the references of the files that `models.agc`
    # links: a command sees the file it is asked about and what it imports, so the uses in `orders.agc` are not there.
    from_definition = answer(("models.agc", where(MODELS, "User\n", 0)), cwd=program)
    assert from_definition["definition"] == report["definition"]
    assert from_definition["references"] == [found for found in report["references"]
                                             if found["span"]["file"] == "models.agc"]


def test_fields_of_two_structs_with_one_name_do_not_mix(program):
    report = answer(("orders.agc", where(ORDERS, "user.age", 5)), cwd=program)
    definition = report["definition"]
    assert (definition["kind"], definition["struct"], definition["signature"]) == ("field", "User", "age: Int")
    assert places(report) == [
        ("orders.agc", *where(ORDERS, "user.age", 5), "read", "total"),
        ("orders.agc", *where(ORDERS, "with(age", 5), "construct", "build"),
        ("models.agc", *where(MODELS, "age: 3", 0), "construct", "make"),
    ]
    # From the field's own declaration the definition is the same, and the references are those of `models.agc`.
    own = answer(("models.agc", where(MODELS, "age: Int")), cwd=program)
    assert own["definition"] == report["definition"]
    assert places(own) == [("models.agc", *where(MODELS, "age: 3"), "construct", "make")]
    user_name = answer(("models.agc", where(MODELS, "name: String\n  age", 0)), cwd=program)
    pet_name = answer(("orders.agc", where(ORDERS, "pet.name", 4)), cwd=program)
    assert (user_name["definition"]["struct"], pet_name["definition"]["struct"]) == ("User", "Pet")
    assert places(pet_name) == [
        ("orders.agc", *where(ORDERS, "pet.name", 4), "read", "pet_name"),
        ("orders.agc", *where(ORDERS, "Pet(name", 4), "construct", "build"),
    ]
    # `name` of User is read nowhere and built in `make`; the `name:` arguments of Pet are not its.
    assert places(user_name) == [("models.agc", *where(MODELS, "name: name", 0), "construct", "make")]


def test_an_enum_and_its_variants_are_found_in_constructors_and_patterns(program):
    variant = answer(("orders.agc", where(ORDERS, "Models.Shape.Circle(radius)", 14)), cwd=program)
    assert (variant["definition"]["kind"], variant["definition"]["enum"], variant["definition"]["signature"]) == (
        "variant", "Shape", "Circle(Float)")
    assert places(variant) == [
        ("orders.agc", *where(ORDERS, "Models.Shape.Circle(radius)", 13), "pattern", "area"),
        ("orders.agc", *where(ORDERS, "Models.Shape.Circle(2.0)", 13), "construct", "build"),
    ]
    enum = answer(("orders.agc", where(ORDERS, "Models.Shape.Square", 8)), cwd=program)
    assert (enum["definition"]["kind"], enum["definition"]["name"]) == ("enum", "Shape")
    assert [(found[3], found[4]) for found in places(enum)] == [
        ("type", "area"), ("pattern", "area"), ("pattern", "area"), ("construct", "build")]
    # A position on the module alias of a constructor selects the enum, as one on the enum does.
    on_alias = answer(("orders.agc", where(ORDERS, "Models.Shape.Square", 1)), cwd=program)
    assert the_set(on_alias) == the_set(enum)


def test_a_constant_is_a_value_wherever_it_is_read(program):
    report = answer(("orders.agc", where(ORDERS, "+ LIMIT", 2)), cwd=program)
    assert (report["definition"]["kind"], report["definition"]["name"], report["definition"]["module"]) == (
        "constant", "LIMIT", "models.agc")
    assert places(report) == [
        ("orders.agc", *where(ORDERS, "{LIMIT", 1), "import", None),
        ("orders.agc", *where(ORDERS, "+ LIMIT", 2), "value", "total"),
        ("models.agc", *where(MODELS, "return LIMIT", 7), "value", "unused"),
    ]


def test_a_constant_used_only_in_a_default_is_a_reference(tmp_path):
    # The value of a default is a use of the name, so a rename built on `refs` must reach it too.
    source = ("RETRIES = 3\n\nstruct Options\n  retries: Int = RETRIES\nend\n\n"
              "def fetch(tries: Int = RETRIES) -> Int\n  return tries\nend\n")
    (tmp_path / "options.agc").write_text(source, encoding="utf-8")
    report = answer(("options.agc", where(source, "RETRIES")), cwd=tmp_path)
    assert (report["definition"]["kind"], report["definition"]["name"]) == ("constant", "RETRIES")
    assert places(report) == [
        ("options.agc", *where(source, "= RETRIES", 2), "value", None),
        ("options.agc", *where(source, "= RETRIES)", 2), "value", "fetch"),
    ]


def test_a_constant_read_through_the_alias_is_a_reference_to_the_member_alone(program):
    reader = "import Models from \"models\"\n\ndef limit() -> Int\n  return Models.LIMIT + 1\nend\n"
    (program / "reader.agc").write_text(reader, encoding="utf-8")
    report = answer(("reader.agc", where(reader, "Models.LIMIT", 8)), cwd=program)
    assert report["definition"]["kind"] == "constant"
    # Like `Models.make(...)`, the reference is the member, so renaming the constant keeps the alias.
    found = places(report)[0]
    assert found == ("reader.agc", *where(reader, "Models.LIMIT", 7), "value", "limit")
    assert end(report["references"][0]["span"]) == where(reader, "Models.LIMIT", 12)


def test_sibling_scopes_keep_their_uses_apart(program):
    first = answer(("orders.agc", where(ORDERS, "for i in names", 4)), cwd=program)
    assert first["definition"]["kind"] == "loop"
    assert places(first) == [("orders.agc", *where(ORDERS, "puts(i)", 5), "binding", "tally")]
    second = answer(("orders.agc", where(ORDERS, "for i in names", 4, 2)), cwd=program)
    assert places(second) == [("orders.agc", *where(ORDERS, "puts(i)", 5, 2), "binding", "tally")]
    # `note` is bound in each branch of the `if`, and each use belongs to its own branch.
    many = answer(("orders.agc", where(ORDERS, 'note = "many"', 1)), cwd=program)
    assert (many["definition"]["kind"], start(many["definition"]["name_span"])) == (
        "local", where(ORDERS, 'note = "many"'))
    assert places(many) == [("orders.agc", *where(ORDERS, "puts(note)", 5, 1), "binding", "tally")]
    few = answer(("orders.agc", where(ORDERS, "puts(note)", 5, 2)), cwd=program)
    assert start(few["definition"]["name_span"]) == where(ORDERS, 'note = "few"')
    assert places(few) == [("orders.agc", *where(ORDERS, "puts(note)", 5, 2), "binding", "tally")]


def test_an_outer_binding_is_used_in_blocks_and_by_compound_assignment(program):
    count = answer(("orders.agc", where(ORDERS, "count = 0", 1)), cwd=program)
    assert places(count) == [
        ("orders.agc", *where(ORDERS, "count += 1", 0), "binding", "tally"),
        ("orders.agc", *where(ORDERS, "count > 1", 0), "binding", "tally"),
        ("orders.agc", *where(ORDERS, "count + loud", 0), "binding", "tally"),
    ]
    suffix = answer(("orders.agc", where(ORDERS, "name + suffix", 7)), cwd=program)
    assert suffix["definition"]["kind"] == "local"
    assert places(suffix) == [("orders.agc", *where(ORDERS, "name + suffix", 7), "binding", "tally")]
    block_param = answer(("orders.agc", where(ORDERS, "name + suffix", 1)), cwd=program)
    assert block_param["definition"]["kind"] == "parameter"
    assert places(block_param) == [("orders.agc", *where(ORDERS, "name + suffix", 0), "binding", "tally")]
    # A parameter and a name bound by a pattern.
    parameter = answer(("orders.agc", where(ORDERS, "user: Models.User", 1)), cwd=program)
    assert (parameter["definition"]["kind"], places(parameter)) == (
        "parameter", [("orders.agc", *where(ORDERS, "user.age", 0), "binding", "total")])
    radius = answer(("orders.agc", where(ORDERS, "radius * radius", 1)), cwd=program)
    assert radius["definition"]["kind"] == "pattern"
    assert [found[1:3] for found in places(radius)] == [where(ORDERS, "radius * radius", 0),
                                                         where(ORDERS, "radius * radius", 9)]


def test_a_builtin_has_no_definition_and_lists_its_calls_and_method_calls(program):
    puts = answer(("orders.agc", where(ORDERS, "puts(i)", 1)), cwd=program)
    assert (puts["definition"], puts["builtin"]) == (None, "puts")
    assert {found["kind"] for found in puts["references"]} == {"call"}
    assert len(puts["references"]) == 4
    mapped = answer(("orders.agc", where(ORDERS, "names.map", 7)), cwd=program)
    assert (mapped["builtin"], mapped["definition"]) == ("List.map", None)
    assert places(mapped) == [("orders.agc", *where(ORDERS, "names.map", 6), "call", "tally")]


def test_every_written_call_form_is_listed_a_method_with_no_parentheses_and_a_piped_function(tmp_path):
    # A node whose span is its name alone is made by a template expansion (syntax/eag.agc) and left out of refs; every
    # written form has more than its name: a target before a method, the arguments of a call.
    source = '''def double(x: Int) -> Int
  return x * 2
end

def main() -> Void
  names = ["a", "b"]
  first = names.first
  count = names.size
  doubled = 5 |> double()
  mapped = names.map do |n| n.upcase end
  puts("#{first}#{count}#{doubled}#{mapped}")
end
'''
    path = tmp_path / "forms.agc"
    path.write_text(source, encoding="utf-8")

    def lines(name):
        result = run(cli() + ["--json", "refs", name, str(path)], env=vm_environment())
        assert result.code == 0, result.stderr
        return [start(found["span"])[0] for found in json.loads(result.stdout)["references"]]

    assert lines("List.first") == [where(source, "names.first")[0]]
    assert lines("List.size") == [where(source, "names.size")[0]]
    assert lines("double") == [where(source, "|> double()")[0]]
    assert lines("List.map") == [where(source, "names.map")[0]]
    assert lines("String.upcase") == [where(source, "n.upcase")[0]]


def test_every_returned_span_asked_back_gives_the_same_answer_and_type_at_agrees(program):
    names = [
        ("orders.agc", where(ORDERS, "Models.make", 8)),
        ("orders.agc", where(ORDERS, "Models.User", 8)),
        ("orders.agc", where(ORDERS, "user.age", 5)),
        ("orders.agc", where(ORDERS, "Models.Shape.Circle(radius)", 14)),
        ("orders.agc", where(ORDERS, "Models.Shape.Square", 8)),
        ("orders.agc", where(ORDERS, "+ LIMIT", 2)),
        ("orders.agc", where(ORDERS, "count = 0", 1)),
        ("orders.agc", where(ORDERS, "for i in names", 4)),
    ]
    for position in names:
        report = answer(position, cwd=program)
        spans = [(found["span"]["file"], start(found["span"])) for found in report["references"]]
        spans.append((report["definition"]["name_span"]["file"], start(report["definition"]["name_span"])))
        # Only a span of the root file can be asked back: a command links the file it is asked about and its imports.
        # The fast tier asks back the first and the last span, the slow tier every one.
        for file, (line, column) in spans if SLOW else spans[:1] + spans[-1:]:
            if file == "orders.agc":
                again = answer((file, (line, column)), cwd=program)
                assert the_set(again) == the_set(report), (position, file, line, column)
    # `type-at` names the same definition at a use of a call, a read and a binding.
    for needle, inside in (("Models.make", 8), ("user.age", 5), ("puts(i)", 5)):
        position = ("orders.agc", where(ORDERS, needle, inside))
        reference = answer(position, cwd=program)
        file, (line, column) = position
        typed = run(cli() + ["--json", "type-at", f"{file}:{line}:{column}"], env=vm_environment(), cwd=program)
        assert typed.code == 0
        definition = json.loads(typed.stdout)["definition"]
        assert definition["name_span"] == reference["definition"]["name_span"]


def test_a_module_reached_twice_is_reported_once_and_the_root_comes_first(program):
    report = answer(("report.agc", where(REPORT, "user.age", 5)), cwd=program)
    assert (report["definition"]["kind"], report["definition"]["struct"]) == ("field", "User")
    files = [found[0] for found in places(report)]
    # The files in the order they were linked: the root, `models` (its first import) and `orders`, which also reaches
    # `models`; the field is not listed twice for it.
    assert files == ["report.agc", "models.agc", "orders.agc", "orders.agc"]
    assert len(set(places(report))) == len(places(report))


def test_text_form_is_the_definition_then_one_line_for_each_reference(program):
    position = where(ORDERS, "user.age", 5)
    result = run(cli() + ["refs", f"orders.agc:{position[0]}:{position[1]}"], env=vm_environment(), cwd=program)
    assert (result.code, result.stderr) == (0, "")
    age = where(MODELS, "age: Int")
    assert result.stdout.split("\n") == [
        f"models.agc:{age[0]}:{age[1]} definition field User.age: Int",
        f"orders.agc:{position[0]}:{position[1]} read in total",
        f"orders.agc:{where(ORDERS, 'with(age', 5)[0]}:{where(ORDERS, 'with(age', 5)[1]} construct in build",
        f"models.agc:{where(MODELS, 'age: 3')[0]}:{where(MODELS, 'age: 3')[1]} construct in make",
        "",
    ]
    nothing = run(cli() + ["refs", "models.agc:%d:%d" % where(MODELS, "unused", 2)], env=vm_environment(), cwd=program)
    assert nothing.stdout.split("\n")[1:] == [""]


def test_a_position_on_no_name_is_query_no_expression_at_the_position(program):
    cases = {
        "a blank": where(ORDERS, "user.age + LIMIT", 8),
        "a keyword": where(ORDERS, "return user"),
        "an import": where(ORDERS, "import Models", 8),
        "a literal": where(ORDERS, "count = 0", 8),
    }
    for label, (line, column) in cases.items():
        diagnostic = problem(refs(("orders.agc", (line, column)), cwd=program), "QUERY-NO-EXPRESSION", 2)
        assert diagnostic["file"] == "orders.agc", label
        assert diagnostic["range"]["start"] == {"line": line, "column": column}, label
    past = problem(refs(("orders.agc", (ORDERS.count("\n") + 40, 3)), cwd=program), "QUERY-NO-EXPRESSION", 2)
    assert past["range"]["start"] == past["range"]["end"]


def test_a_check_error_is_exit_1_with_its_code_and_a_mistake_in_the_words_is_query_usage(program):
    (program / "bad.agc").write_text('def f() -> Int\n  return "x"\nend\n', encoding="utf-8")
    assert problem(refs(("bad.agc", (2, 10)), cwd=program), "CHECK-TYPE-MISMATCH", 1)["file"] == "bad.agc"
    # The other position rows of QueryOptions.parse are type-at's (tests/test_spec_type_at.py); a line 0 and a missing
    # file are checked again by refs (compiler/app/cli_query.agc).
    for words in ([""], ["orders.agc:0:3"], ["total", "absent"], ["absent.agc:1:1"], ["--stdin", "a.agc:1"]):
        result = run(cli() + ["--json", "refs", *words], env=vm_environment(), cwd=program, stdin="")
        diagnostic = problem(result, "QUERY-USAGE", 2)
        assert diagnostic["file"] == "<arguments>", words


def test_the_buffer_on_standard_input_wins_over_the_file_on_the_disk(program):
    buffer = "def double(n: Int) -> Int\n  return n * 2\nend\n"
    report = answer(("orders.agc", (2, 10)), "--stdin", cwd=program, stdin=buffer)
    assert (report["definition"]["kind"], places(report)) == ("parameter", [("orders.agc", 2, 10, "binding", "double")])
    assert (program / "orders.agc").read_text(encoding="utf-8") == ORDERS


def as_set(report):
    """The definition, the builtin and the references in a fixed order: the order of the references follows the files as
    they were linked, which depends on the file the question starts from."""
    ordered = sorted(report["references"], key=lambda found: (found["span"]["file"], start(found["span"])))
    return report["definition"], report["builtin"], ordered


def symbol_match(name, *paths, cwd):
    result = run(cli() + ["--json", "symbol", name, *paths], env=vm_environment(), cwd=cwd)
    assert (result.code, result.stderr) == (0, "")
    matches = json.loads(result.stdout)["matches"]
    assert len(matches) == 1, name
    return matches[0]


# A name, and a position of the same declaration: the file, the text to look for and how far into it.
DECLARATIONS = [
    ("Models.make", "orders.agc", ORDERS, "Models.make", 8),
    ("make", "orders.agc", ORDERS, "Models.make", 8),
    ("Models.User", "orders.agc", ORDERS, "Models.User", 8),
    ("User", "orders.agc", ORDERS, "Models.User", 8),
    ("User.age", "orders.agc", ORDERS, "user.age", 5),
    ("Models.User.age", "orders.agc", ORDERS, "user.age", 5),
    ("Pet.name", "orders.agc", ORDERS, "pet.name", 4),
    ("Models.Shape.Circle", "orders.agc", ORDERS, "Models.Shape.Circle(radius)", 14),
    ("Shape.Square", "orders.agc", ORDERS, "Models.Shape.Square", 14),
    ("Models.Shape", "orders.agc", ORDERS, "Models.Shape.Square", 8),
    ("LIMIT", "orders.agc", ORDERS, "+ LIMIT", 2),
    ("unused", "models.agc", MODELS, "unused", 2),
]


def test_a_name_selects_what_its_position_selects_and_the_definition_is_the_match_of_symbol(program):
    for name, file, source, needle, inside in DECLARATIONS:
        by_name = told(name, ".", cwd=program)
        by_position = told(spot(file, source, needle, inside), ".", cwd=program)
        assert as_set(by_name) == as_set(by_position), name
        assert by_name["query"] == name
        # The definition has the fields of a `symbol` match, `doc` and the type of a field or the payload of a variant
        # included, and is that match.
        assert by_name["definition"] == symbol_match(name, ".", cwd=program), name
    assert told("User", cwd=program)["definition"]["doc"] == "A user."
    age = told("User.age", cwd=program)["definition"]
    assert (age["struct"], age["type"], age["signature"]) == ("User", "Int", "age: Int")
    circle = told("Shape.Circle", cwd=program)["definition"]
    assert (circle["enum"], circle["payload"]) == ("Shape", ["Float"])
    # A local has the same fields; its kind is the binding's and it has no doc.
    local = answer(("orders.agc", where(ORDERS, "user: Models.User", 1)), cwd=program)["definition"]
    assert (local["kind"], local["doc"], local["exported"]) == ("parameter", None, False)
    assert set(local) == set(told("make", cwd=program)["definition"])


def test_a_name_lists_the_uses_in_every_file_of_the_paths_and_the_text_form_reads_like_the_position_form(program):
    report = told("Models.User.age", cwd=program)
    assert places(report) == [
        ("models.agc", *where(MODELS, "age: 3"), "construct", "make"),
        ("orders.agc", *where(ORDERS, "user.age", 5), "read", "total"),
        ("orders.agc", *where(ORDERS, "with(age", 5), "construct", "build"),
        ("report.agc", *where(REPORT, "user.age", 5), "read", "render"),
    ]
    text = ask("Models.User.age", cwd=program, style="--ai")
    assert (text.code, text.stderr) == (0, "")
    age = where(MODELS, "age: Int")
    assert text.stdout.split("\n")[0] == f"models.agc:{age[0]}:{age[1]} definition field User.age: Int"
    assert len(text.stdout.split("\n")) == 6


def test_paths_link_more_files_so_a_file_that_only_imports_the_target_is_seen(program):
    position = spot("models.agc", MODELS, "struct User", 7)
    alone = told(position, cwd=program)
    assert {found[0] for found in places(alone)} == {"models.agc"}
    # `orders.agc` imports `models.agc`; `report.agc` imports both.
    with_orders = told(position, "orders.agc", cwd=program)
    assert {found[0] for found in places(with_orders)} == {"models.agc", "orders.agc"}
    everything = told(position, ".", cwd=program)
    assert {found[0] for found in places(everything)} == {"models.agc", "orders.agc", "report.agc"}
    report_only = told(position, "report.agc", cwd=program)
    assert as_set(report_only) == as_set(everything)
    assert [found for found in places(everything) if found[0] == "report.agc"] == [
        ("report.agc", *where(REPORT, "Models.User", 7), "type", "render")]
    # The file of the position comes first, then the others in the order they were linked; a file is listed once.
    assert places(everything)[0][0] == "models.agc"
    from_orders = told(spot("orders.agc", ORDERS, "Models.User", 8), ".", cwd=program)
    assert [found[0] for found in places(from_orders)][:2] == ["orders.agc", "orders.agc"]
    assert len(set(places(everything))) == len(places(everything))
    assert (everything["skipped"], everything["builtin"]) == ([], None)


def test_with_paths_every_span_asked_back_gives_the_same_set(program):
    for name in ("Models.make", "Models.User", "User.age", "Shape.Circle", "Models.Shape", "LIMIT"):
        report = told(name, ".", cwd=program)
        spans = [found["span"] for found in report["references"]] + [report["definition"]["name_span"]]
        assert len(spans) > 2, name
        for span in spans if SLOW else spans[:1] + spans[-1:]:
            line, column = start(span)
            again = told(f"{span['file']}:{line}:{column}", ".", cwd=program)
            assert as_set(again) == as_set(report), (name, span["file"], line, column)


def test_a_path_that_does_not_link_is_skipped_and_the_file_of_the_position_must_link(program):
    (program / "broken.agc").write_text("def broken(\n", encoding="utf-8")
    position = spot("models.agc", MODELS, "def make(", 4)
    for report in (told(position, ".", cwd=program), told("make", ".", cwd=program)):
        assert [(left["file"], left["diagnostic"]["code"]) for left in report["skipped"]] == [
            ("broken.agc", "LEX-UNCLOSED-DELIMITER")]
        assert report["definition"]["name"] == "make" and len(report["references"]) == 4
    text = ask("make", ".", cwd=program, style="--ai")
    assert (text.code, text.stderr.strip()) == (0, "skipped broken.agc: LEX-UNCLOSED-DELIMITER")
    # The file of the position is a root of its own: when it does not link there is nothing to ask about.
    broken = problem(ask("broken.agc:1:1", ".", cwd=program), "LEX-UNCLOSED-DELIMITER", 1)
    assert broken["file"] == "broken.agc"
    # So is a name when every file is left out.
    lonely = program / "lonely"
    lonely.mkdir()
    (lonely / "only.agc").write_text("def only(\n", encoding="utf-8")
    assert problem(ask("only", "lonely", cwd=program), "LEX-UNCLOSED-DELIMITER", 1)["file"] == "lonely/only.agc"
    # A file that links but whose dependency does not is skipped with that file's diagnostic.
    (program / "needy.agc").write_text('import Gone from "./gone"\n\ndef needy() -> Int\n  return 1\nend\n',
                                       encoding="utf-8")
    report = told("make", ".", cwd=program)
    assert sorted((left["file"], left["diagnostic"]["code"]) for left in report["skipped"]) == [
        ("broken.agc", "LEX-UNCLOSED-DELIMITER"), ("lonely/only.agc", "LEX-UNCLOSED-DELIMITER"),
        ("needy.agc", "CHECK-IMPORT-IO")]


def test_a_name_that_nothing_declares_is_not_found_and_one_that_several_declarations_answer_to_is_ambiguous(tmp_path):
    for name, text in (("one.agc", "def shared() -> Int\n  return 1\nend\n"),
                       ("two.agc", "def shared() -> Int\n  return 2\nend\n"),
                       ("use_one.agc", 'import M from "one"\n\ndef a() -> Int\n  return M.shared()\nend\n'),
                       ("use_two.agc", 'import M from "two"\n\ndef b() -> Int\n  return M.shared()\nend\n')):
        (tmp_path / name).write_text(text, encoding="utf-8")
    missing = problem(ask("sharedd", cwd=tmp_path), "QUERY-NOT-FOUND", 2)
    assert missing["file"] == "<arguments>" and missing["help"]
    assert missing["range"] == {"start": {"line": 1, "column": 1}, "end": {"line": 1, "column": 1}}
    for name in ("shared", "M.shared"):
        ambiguous = problem(ask(name, cwd=tmp_path), "QUERY-AMBIGUOUS-NAME", 2)
        assert ambiguous["file"] == "<arguments>"
        assert ambiguous["range"] == {"start": {"line": 1, "column": 1}, "end": {"line": 1, "column": 1}}
        # The help names each candidate as FILE:LINE:COL, which is the position form.
        candidates = re.findall(r"[\w./]+:\d+:\d+", ambiguous["help"])
        assert candidates == ["one.agc:1:5", "two.agc:1:5"], name
        found = [told(candidate, ".", cwd=tmp_path) for candidate in candidates]
        assert [report["definition"]["module"] for report in found] == ["one.agc", "two.agc"]
        assert [[use["span"]["file"] for use in report["references"]] for report in found] == [
            ["use_one.agc"], ["use_two.agc"]]
    # The paths decide which declarations a name sees.
    assert told("M.shared", "one.agc", "use_one.agc", cwd=tmp_path)["definition"]["module"] == "one.agc"
    assert problem(ask("M.shared", "one.agc", "use_one.agc", "use_two.agc", cwd=tmp_path),
                   "QUERY-AMBIGUOUS-NAME", 2)
    # Two files that declare `main` do not mix: every module has its own prefix.
    (tmp_path / "a.agc").write_text("def main() -> Void\n  main()\nend\n", encoding="utf-8")
    (tmp_path / "b.agc").write_text('def main() -> Void\n  puts("b")\n  main()\nend\n', encoding="utf-8")
    mains = told("a.agc:1:6", "b.agc", cwd=tmp_path)
    assert places(mains) == [("a.agc", 2, 3, "call", "main")]
    assert places(told("b.agc:1:6", "a.agc", cwd=tmp_path)) == [("b.agc", 3, 3, "call", "main")]
    assert problem(ask("main", "a.agc", "b.agc", cwd=tmp_path), "QUERY-AMBIGUOUS-NAME", 2)


def test_refs_groups_gc_calls_and_function_values(tmp_path):
    (tmp_path / "main.agc").write_text("""def main() -> Void
  GC.start
  GC.collect
  GC.collect()
  f = &GC.collect
  f.call()
end
""")
    report = told("GC.start", "main.agc", cwd=tmp_path)
    assert [(line, col, kind) for _, line, col, kind, _ in places(report)] == [
        (2, 3, "call"), (3, 3, "call"), (4, 3, "call"), (5, 8, "value")]


def test_a_builtin_is_found_by_name_with_no_definition(program):
    for name, needle, inside in (("puts", "puts(i)", 1), ("List.map", "names.map", 7)):
        by_name = told(name, "orders.agc", cwd=program)
        assert (by_name["definition"], by_name["builtin"]) == (None, name)
        assert as_set(by_name) == as_set(told(spot("orders.agc", ORDERS, needle, inside), cwd=program))
    nothing = told("File.read_text", ".", cwd=program)
    assert (nothing["definition"], nothing["builtin"], nothing["references"]) == (None, "File.read_text", [])
    assert problem(ask("Nope.read", ".", cwd=program), "QUERY-NOT-FOUND", 2)


def test_a_std_module_is_named_with_its_std_path_or_through_the_alias_of_a_file(program):
    (program / "queued.agc").write_text(
        'import Q from "std/queue"\n\ndef fresh() -> Int\n  q: Q.Queue[Int] = Q.new()\n  return Q.size(q)\nend\n', encoding="utf-8")
    through_path = told("std/queue.new", "queued.agc", cwd=program)
    assert (through_path["definition"]["module"], through_path["definition"]["kind"]) == ("std/queue.agc", "function")
    assert ("queued.agc", 4, 23, "call", "fresh") in places(through_path)
    assert as_set(told("Q.new", "queued.agc", cwd=program)) == as_set(through_path)
    assert as_set(told("queued.agc:4:23", cwd=program)) == as_set(through_path)
    field = told("std/queue.Popped.value", "queued.agc", cwd=program)
    assert (field["definition"]["kind"], field["definition"]["struct"]) == ("field", "Popped")


def test_a_position_on_a_name_of_an_import_list_selects_the_imported_declaration(program):
    expected = told("make", ".", cwd=program)
    for needle, inside in (("make as create", 0), ("make as create", 3), ("create}", 2)):
        report = told(spot("orders.agc", ORDERS, needle, inside), cwd=program)
        assert as_set(report)[:2] == as_set(expected)[:2], (needle, inside)
        assert places(report)[0][0] == "orders.agc" or report["references"] == []
    constant = told(spot("orders.agc", ORDERS, "{LIMIT", 2), ".", cwd=program)
    assert as_set(constant) == as_set(told("LIMIT", ".", cwd=program))
    assert constant["definition"]["kind"] == "constant"
    # An alias names a module and the path is text: neither is a declaration.
    for needle, inside in (("Models from", 1), ('"models"', 2), ("from", 1), ("import", 2)):
        diagnostic = problem(refs(("orders.agc", where(ORDERS, needle, inside)), cwd=program), "QUERY-NO-EXPRESSION", 2)
        assert diagnostic["file"] == "orders.agc", needle


def test_an_import_list_and_a_re_export_name_the_declaration_with_their_own_kinds(program):
    (program / "facade.agc").write_text(FACADE, encoding="utf-8")
    (program / "through.agc").write_text(THROUGH, encoding="utf-8")
    report = told("make", ".", cwd=program)
    # The exported name of `make as create` is the reference, not the alias; the re-export is of kind `export`.
    assert places(report) == [
        ("facade.agc", *where(FACADE, "make"), "export", None),
        ("orders.agc", *where(ORDERS, "make as create"), "import", None),
        ("orders.agc", *where(ORDERS, "Models.make(", 7), "call", "build"),
        ("orders.agc", *where(ORDERS, "create(", 0), "call", "build"),
        ("orders.agc", *where(ORDERS, "Models.make()", 7), "call", "build"),
        ("through.agc", *where(THROUGH, "make"), "call", "build"),
    ]
    named = report["references"][1]["span"]
    assert end(named) == where(ORDERS, "make as create", 4)
    # Asked from the name of the import list, the answer is the same, the root file first.
    from_import = told(spot("orders.agc", ORDERS, "make as create", 1), ".", cwd=program)
    assert from_import["definition"] == report["definition"]
    assert sorted(places(from_import)) == sorted(places(report))
    # A name through a re-export, and two entries of one name in one list: one row for each, none twice.
    (program / "twice.agc").write_text('import {make} from "facade"\nimport {make as again, make as other} from "models"\n',
                                       encoding="utf-8")
    twice = [place[1:4] for place in places(told("make", ".", cwd=program)) if place[0] == "twice.agc"]
    assert twice == [(1, 9, "import"), (2, 9, "import"), (2, 24, "import")]
    # The text form lists the kind.
    text = ask("make", ".", cwd=program, style="--ai")
    assert (text.code, text.stderr) == (0, "")
    assert re.search(r"^orders\.agc:2:\d+ import$", text.stdout, re.MULTILINE)


def test_a_check_error_of_a_path_is_exit_1_and_the_standard_input_stands_for_a_file_of_the_paths(program):
    (program / "bad.agc").write_text('def f() -> Int\n  return "x"\nend\n', encoding="utf-8")
    assert problem(ask("make", ".", cwd=program), "CHECK-TYPE-MISMATCH", 1)["file"] == "bad.agc"
    assert problem(ask(spot("models.agc", MODELS, "def make(", 4), "bad.agc", cwd=program),
                   "CHECK-TYPE-MISMATCH", 1)["file"] == "bad.agc"
    (program / "bad.agc").unlink()
    # A buffer for `models.agc`: it is searched first, the disk is not written.
    buffer = MODELS + "\ndef fresh() -> Int\n  return 1\nend\n"
    report = told("fresh", "orders.agc", "--stdin", "models.agc", cwd=program, stdin=buffer)
    assert (report["definition"]["module"], report["definition"]["name"], report["references"]) == (
        "models.agc", "fresh", [])
    assert start(report["definition"]["name_span"]) == where(buffer, "fresh")
    by_position = told("--stdin", spot("orders.agc", ORDERS, "Models.make", 8), "models.agc", cwd=program,
                       stdin=ORDERS + "\ndef extra() -> Int\n  return total(Models.make(\"z\"))\nend\n")
    assert by_position["definition"]["name"] == "make"
    assert (program / "models.agc").read_text(encoding="utf-8") == MODELS


def test_a_main_of_a_root_keeps_its_signature_and_one_of_an_imported_file_is_not_checked(tmp_path):
    (tmp_path / "bad.agc").write_text('def main(x: Int) -> Void\n  puts("a")\nend\n', encoding="utf-8")
    (tmp_path / "other.agc").write_text("def other() -> Int\n  return 1\nend\n", encoding="utf-8")
    (tmp_path / "user.agc").write_text('import L from "lib"\n\ndef f() -> Int\n  return L.g()\nend\n', encoding="utf-8")
    (tmp_path / "lib.agc").write_text(
        "def main(x: Int) -> Int\n  return x\nend\n\ndef g() -> Int\n  return 1\nend\n", encoding="utf-8")
    # The root of a position, alone or with other roots, is checked as `type-at` checks it.
    for words in (["bad.agc:1:5"], ["bad.agc:1:5", "other.agc"], ["other.agc:1:5", "bad.agc"]):
        diagnostic = problem(ask(*words, cwd=tmp_path), "CHECK-MAIN", 1)
        assert (diagnostic["file"], diagnostic["range"]["start"]) == ("bad.agc", {"line": 1, "column": 1}), words
    assert told("user.agc:3:5", cwd=tmp_path)["definition"]["name"] == "f"


def test_a_file_name_is_not_found_with_a_hint_and_partial_goes_with_a_position_alone(program):
    hinted = problem(ask("models.agc", cwd=program), "QUERY-NOT-FOUND", 2)
    assert "models.agc:LINE:COL" in hinted["help"]
    for words in (["total", "--partial"], [spot("orders.agc", ORDERS, "total"), "models.agc", "--partial"]):
        assert problem(ask(*words, cwd=program), "QUERY-USAGE", 2)["file"] == "<arguments>", words


# A resource is found by its definition, through the alias of another file and in the result of its block, where the
# parser wraps it in Result.
def test_a_resource_is_found_in_the_signatures_of_its_block_and_of_another_file(tmp_path):
    db = ('extern "libdb.so"\n'
           "  resource Db, free: db_close\n"
           "  def db_open(path: C.String) -> Db\n"
           "end\n")
    use = 'import Raw from "db"\n\ndef count(db: Raw.Db) -> Int\n  return 0\nend\n'
    (tmp_path / "db.agc").write_text(db, encoding="utf-8")
    (tmp_path / "use.agc").write_text(use, encoding="utf-8")
    for words in (["Raw.Db", "use.agc"], [spot("db.agc", db, "Db,"), "."]):
        report = told(*words, cwd=tmp_path)
        definition = report["definition"]
        assert (definition["kind"], definition["name"], definition["module"]) == ("resource", "Db", "db.agc"), words
        assert start(definition["name_span"]) == where(db, "Db,"), words
        assert sorted(places(report)) == [
            ("db.agc", *where(db, "Db\nend"), "type", "db_open"),
            ("use.agc", *where(use, "Db)"), "type", "count"),
        ], words


# An extern function with an out parameter has a record (Sqlite3Open) declared at the function's name: a question at
# the name or at a call is about the function, and a field of the record is defined at its out parameter.
NATIVE = '''extern "libsqlite3.so.0"
  resource Db, free: sqlite3_close_v2
  def sqlite3_open(filename: C.String, out db: Db) -> C.Int32
end

def main() -> Void
  opened = sqlite3_open(":memory:")
  Native.close(opened.db)
end
'''


def test_an_extern_function_with_an_out_parameter_is_found_at_its_name_and_calls(tmp_path):
    (tmp_path / "native.agc").write_text(NATIVE, encoding="utf-8")
    call = ("native.agc", where(NATIVE, "sqlite3_open(\":", 0))
    for position in (call, ("native.agc", where(NATIVE, "sqlite3_open(filename", 0))):
        report = answer(position, cwd=tmp_path)
        definition = report["definition"]
        assert (definition["kind"], definition["name"]) == ("function", "sqlite3_open")
        assert start(definition["name_span"]) == where(NATIVE, "sqlite3_open(filename", 0)
        assert places(report) == [("native.agc", *call[1], "call", "main")]
    typed = run(cli() + ["--json", "type-at", "native.agc:%d:%d" % call[1]], env=vm_environment(), cwd=tmp_path)
    found = json.loads(typed.stdout)
    assert (typed.code, found["type"], found["definition"]["kind"]) == (0, "Sqlite3Open", "function")
    field = answer(("native.agc", where(NATIVE, "opened.db", 7)), cwd=tmp_path)
    assert (field["definition"]["kind"], field["definition"]["struct"], field["definition"]["signature"]) == (
        "field", "Sqlite3Open", "db: Db")
    assert start(field["definition"]["name_span"]) == where(NATIVE, "db: Db", 0)
    assert places(field) == [("native.agc", *where(NATIVE, "opened.db", 7), "read", "main")]


FACADE = 'import Models from "models"\n\nexport Models.make\nexport Models.User\n'
THROUGH = 'import Facade from "facade"\n\ndef build() -> Int\n  return Facade.make("a").age\nend\n'


def test_the_name_of_a_re_export_is_the_original_declaration_and_its_uses_through_the_facade_are_references(program):
    (program / "facade.agc").write_text(FACADE, encoding="utf-8")
    (program / "through.agc").write_text(THROUGH, encoding="utf-8")
    report = told(spot("facade.agc", FACADE, "make", 1), "through.agc", cwd=program)
    definition = report["definition"]
    assert (definition["kind"], definition["name"], definition["module"]) == ("function", "make", "models.agc")
    assert start(definition["name_span"]) == where(MODELS, "make(name")
    assert ("through.agc", *where(THROUGH, "make", 0), "call", "build") in places(report)


def test_type_members_is_a_use_of_the_type_name_alone(tmp_path):
    models = "struct User\n  name: String\nend\n"
    main = (
        'import Models from "models"\n'
        'import {User} from "models"\n\n'
        "def main() -> Void\n"
        "  puts(User.members.size)\n"
        "  puts(Models.User.members.size)\n"
        "end\n"
    )
    (tmp_path / "models.agc").write_text(models, encoding="utf-8")
    (tmp_path / "main.agc").write_text(main, encoding="utf-8")
    report = answer(("main.agc", where(main, "User.members", 1)), cwd=tmp_path)
    assert (report["definition"]["kind"], report["definition"]["name"]) == ("struct", "User")
    found = [(start(item["span"]), end(item["span"]))
             for item in report["references"] if item["span"]["file"] == "main.agc"]
    assert found == [
        (where(main, "{User}", 1), where(main, "{User}", 5)),
        (where(main, "User.members", 0), where(main, "User.members", 4)),
        (where(main, "Models.User.members", 7), where(main, "Models.User.members", 11)),
    ]


def test_a_name_inside_a_module_block_is_found_by_position_and_by_name_with_the_uses_in_the_order_of_the_text(tmp_path):
    write_agents(tmp_path)
    local = answer(("agents.agc", where(AGENTS, "total = n")), cwd=tmp_path)
    assert (local["definition"]["kind"], local["definition"]["module"]) == ("local", "agents.agc")
    assert places(local) == [("agents.agc", *where(AGENTS, "total >"), "binding", "clamp"),
                             ("agents.agc", *where(AGENTS, "total\n  end"), "binding", "clamp")]
    # A file and its blocks are several modules, which another file is linked between; the uses of a file still come
    # in the order of its text, asked from inside a block or outside.
    limit = [("agents.agc", *where(AGENTS, "{LIMIT", 1), "import", None),
             ("agents.agc", *where(AGENTS, "LIMIT if"), "value", "clamp"),
             ("agents.agc", *where(AGENTS, "LIMIT\n"), "value", "clamp"),
             ("agents.agc", *where(AGENTS, "+ LIMIT)", 2), "value", "main"),
             ("limits.agc", *where(LIMITS, "+ LIMIT", 2), "value", "cap")]
    for needle, inside in (("+ LIMIT)", 2), ("LIMIT if", 0)):
        report = answer(("agents.agc", where(AGENTS, needle, inside)), cwd=tmp_path)
        assert (report["definition"]["module"], places(report)) == ("limits.agc", limit), needle
    # An exported function of a block, by each name that writes it and by position: its file is the definition's.
    uses = told("Counter.start", ".", cwd=tmp_path)
    assert as_set(told("Agents.Counter.start", ".", cwd=tmp_path)) == as_set(uses)
    assert as_set(told(spot("user.agc", AGENTS_USER, "Counter.start", 8), ".", cwd=tmp_path)) == as_set(uses)
    assert uses["definition"] == symbol_match("Counter.start", ".", cwd=tmp_path)
    assert (uses["definition"]["module"], start(uses["definition"]["name_span"])) == ("agents.agc",
                                                                                      where(AGENTS, "start(initial"))
    assert [(found[0], found[4]) for found in places(uses)] == [("agents.agc", "peek"), ("agents.agc", "main"),
                                                                 ("user.agc", "main")]


def test_a_module_block_is_used_where_its_name_is_written_in_front_of_one_of_its_names(tmp_path):
    write_agents(tmp_path, more=True)
    by_name = told("Counter", ".", cwd=tmp_path)
    by_position = told(spot("agents.agc", AGENTS, "Counter\n"), ".", cwd=tmp_path)
    assert as_set(by_position) == as_set(by_name)
    assert by_name["definition"] == symbol_match("Counter", ".", cwd=tmp_path)
    # Its file, an alias import, a name import (`C`) and a re-export; the name of the import list (not its alias) and of
    # the re-export are references of their own kinds.
    assert places(by_name) == [("agents.agc", *where(AGENTS, "Counter.start(1)"), "qualifier", "peek"),
                               ("agents.agc", *where(AGENTS, "Counter.start(cap"), "qualifier", "main"),
                               ("facade.agc", *where(AGENTS_FACADE, "Counter"), "export", None),
                               ("named.agc", *where(AGENTS_NAMED, "Counter as C"), "import", None),
                               ("named.agc", *where(AGENTS_NAMED, "C.start"), "qualifier", "main"),
                               ("through.agc", *where(AGENTS_THROUGH, "Counter.start"), "qualifier", "main"),
                               ("user.agc", *where(AGENTS_USER, "Counter.start"), "qualifier", "main")]
    assert end(by_name["references"][0]["span"]) == where(AGENTS, "Counter.start(1)", 7)
    imported = [found for found in by_name["references"] if found["kind"] == "import"]
    assert [end(found["span"]) for found in imported] == [where(AGENTS_NAMED, "Counter as C", 7)]
    # Asked from the name of the import list or of the re-export, the answer is the same.
    for file, source, needle, inside in (("named.agc", AGENTS_NAMED, "Counter as C", 1),
                                         ("named.agc", AGENTS_NAMED, "as C", 3),
                                         ("facade.agc", AGENTS_FACADE, "Counter", 1)):
        assert as_set(told(spot(file, source, needle, inside), ".", cwd=tmp_path)) == as_set(by_name), needle
    text = ask("Counter", "agents.agc", cwd=tmp_path, style="--ai")
    assert text.stdout.split("\n")[0] == "agents.agc:%d:%d definition module Counter" % where(AGENTS, "Counter\n")


def test_a_block_imported_by_name_is_the_original_block_and_a_sibling_block_has_no_import_row(tmp_path):
    write_agents(tmp_path, more=True)
    via = 'import {Counter as K} from "facade"\n\ndef main() -> Void\n  puts(K.start(1).count)\nend\n'
    (tmp_path / "via.agc").write_text(via, encoding="utf-8")
    report = told("Counter", ".", cwd=tmp_path)
    assert ("via.agc", *where(via, "Counter as K"), "import", None) in places(report)
    lib = "module One\n  def start() -> Int = 1\nend\n\nmodule Two\n  def start() -> Int = 2\nend\n"
    use = 'import {One as O} from "lib"\n\ndef main() -> Void\n  puts(O.start())\nend\n'
    (tmp_path / "lib.agc").write_text(lib, encoding="utf-8")
    (tmp_path / "use.agc").write_text(use, encoding="utf-8")
    one = told("One", ".", cwd=tmp_path)
    assert [place[3] for place in places(one) if place[0] == "use.agc"] == ["import", "qualifier"]
    two = told("Two", ".", cwd=tmp_path)
    assert [place for place in places(two) if place[0] == "use.agc"] == []


def test_two_blocks_that_declare_one_name_keep_their_uses_apart(tmp_path):
    (tmp_path / "twins.agc").write_text(TWINS, encoding="utf-8")
    first = answer(("twins.agc", where(TWINS, "start() -> Int = 1")), cwd=tmp_path)
    assert places(first) == [("twins.agc", *where(TWINS, "start() * 10"), "call", "main")]
    block = answer(("twins.agc", where(TWINS, "B\n")), cwd=tmp_path)
    assert places(block) == [("twins.agc", *where(TWINS, "B.start()"), "qualifier", "main")]
    # A variant written through its block (`A.Kind.One`) is one use of the block, at its first part.
    other = answer(("twins.agc", where(TWINS, "A\n")), cwd=tmp_path)
    assert [start(found["span"]) for found in other["references"]] == [
        where(TWINS, "A.start()"), where(TWINS, "A.Kind.One"), where(TWINS, "A.Kind.Two")]
    problem(ask("start", "twins.agc", cwd=tmp_path), "QUERY-AMBIGUOUS-NAME", 2)


SERVER = '''import HTTP from "std/http"
import {Request} from "std/http"

def handle(request: Request) -> Result[HTTP.Response]
  return ok(HTTP.Response(status: 200, headers: [], body: request.body))
end

def main() -> Void
  made = HTTP.Request(method: "GET", target: "/", path: "/", headers: [], body: "".bytes)
  puts(handle(made).unwrap!.status)
end
'''


def test_a_builtin_type_that_std_re_exports_is_found_by_its_written_names(tmp_path):
    # Request of std/http is the builtin HttpWire.Request: `symbol` and `refs` find it at its `export` line, and the
    # uses of every linked file, written `Request`, `HTTP.Request`, or read as a field.
    (tmp_path / "server.agc").write_text(SERVER, encoding="utf-8")
    definition = symbol_match("HTTP.Request", "server.agc", cwd=tmp_path)
    assert (definition["kind"], definition["name"], definition["module"]) == ("struct", "Request", "std/http.agc")
    for name in ("Request", "HTTP.Request"):
        report = told(name, "server.agc", cwd=tmp_path)
        assert report["definition"] == definition, name
        own = [place for place in places(report) if place[0] == "server.agc"]
        assert own == [("server.agc", *where(SERVER, "{Request", 1), "import", None),
                       ("server.agc", *where(SERVER, "Request) ->"), "type", "handle"),
                       ("server.agc", *where(SERVER, "Request(method"), "construct", "main")], name
    body = told("HTTP.Request.body", "server.agc", cwd=tmp_path)
    assert ("server.agc", *where(SERVER, "body))"), "read", "handle") in places(body)
    assert (body["definition"]["kind"], body["definition"]["name"]) == ("field", "body")
    # By position, on the type and on a read of its field, the definition is the same, and no builtin name shows.
    for needle, found in (("Request(method", report), ("body))", body)):
        at = answer(("server.agc", where(SERVER, needle)), cwd=tmp_path)
        assert (at["definition"], at["builtin"]) == (found["definition"], None), needle


@pytest.fixture
def named(tmp_path):
    (tmp_path / "lib.agc").write_text(NAMED_LIB, encoding="utf-8")
    (tmp_path / "use.agc").write_text(NAMED_USE, encoding="utf-8")
    return tmp_path


def test_a_parameter_is_used_by_name_at_each_call_that_binds_it(named):
    report = told(spot("lib.agc", NAMED_LIB, "factor: Int = 2"), ".", cwd=named)
    assert (report["definition"]["kind"], report["definition"]["name"]) == ("parameter", "factor")
    # The use in the body, the call by name in the file itself, and the calls of use.agc: through the alias, through an
    # import list and in a pipe. `other` has a `factor` of its own, and the local `factor` given as the value is not
    # the parameter.
    assert places(report) == [
        ("lib.agc", *where(NAMED_LIB, "factor\nend"), "binding", "scale"),
        ("lib.agc", *where(NAMED_LIB, "factor: 2"), "argument", "doubled"),
        ("use.agc", *where(NAMED_USE, "factor: factor"), "argument", "by_name"),
        ("use.agc", *where(NAMED_USE, "factor: 3"), "argument", "by_name"),
        ("use.agc", *where(NAMED_USE, "factor: 2"), "argument", "by_name"),
    ]
    # The span is the name alone.
    assert end(report["references"][2]["span"]) == where(NAMED_USE, ": factor")
    # From the name at a call the answer is the same, the file asked about first.
    on_name = answer(("use.agc", where(NAMED_USE, "factor: 3")), cwd=named)
    assert on_name["definition"] == report["definition"]
    assert sorted(places(on_name)) == sorted(places(report))
    other = answer(("use.agc", where(NAMED_USE, "factor: 1")), cwd=named)
    assert (start(other["definition"]["name_span"]), places(other)) == (where(NAMED_LIB, "factor: Int = 3"), [
        ("use.agc", *where(NAMED_USE, "factor: 1"), "argument", "by_name"),
        ("lib.agc", *where(NAMED_LIB, "factor\nend", 0, 2), "binding", "other"),
    ])
    local = answer(("use.agc", where(NAMED_USE, "factor = 5")), cwd=named)
    assert places(local) == [("use.agc", *where(NAMED_USE, "factor)"), "binding", "by_name")]


def test_a_generic_a_block_and_a_std_function_are_used_by_name_too(named):
    for needle, declared in (("fallback: 0", "fallback: T"), ("count: 2", "count: Int")):
        report = answer(("use.agc", where(NAMED_USE, needle)), cwd=named)
        assert start(report["definition"]["name_span"]) == where(NAMED_LIB, declared), needle
        assert places(report)[0] == ("use.agc", *where(NAMED_USE, needle), "argument", "by_name"), needle
    std = answer(("use.agc", where(NAMED_USE, "fallback: \"x/y\"")), cwd=named)
    assert (std["definition"]["kind"], std["definition"]["module"]) == ("parameter", "std/mime.agc")
    assert places(std)[0] == ("use.agc", *where(NAMED_USE, "fallback: \"x/y\""), "argument", "kind")
    # A builtin declares no parameter: the name of its argument is no expression, as before.
    problem(refs(("use.agc", where(NAMED_USE, "separator")), cwd=named), "QUERY-NO-EXPRESSION", 2)


ORM = """@Derivation(row)
def to_row[T](value: T) -> String = "r"

@Derivation(row)
def row_schema[T]() -> String = "s"
"""

DERIVING = """import Orm from "orm"

@Derive(Orm.row, key)
struct Dot
  x: Int
end

def main() -> Void
  puts(Dot(x: 1).to_row + Dot.row_schema + Dot(x: 1).key)
end
"""


@pytest.fixture
def deriving(tmp_path):
    (tmp_path / "orm.agc").write_text(ORM, encoding="utf-8")
    (tmp_path / "main.agc").write_text(DERIVING, encoding="utf-8")
    return tmp_path


def test_a_group_in_an_attribute_is_a_use_of_each_function_of_the_group(deriving):
    """`row` of `@Derive(Orm.row)` stands for the first function of the group; every function of the group counts the
    attributes that name it, `@Derivation(row)` above each function too."""
    on_group = answer(("main.agc", where(DERIVING, "row,")), cwd=deriving)
    assert (on_group["definition"]["name"], on_group["definition"]["module"]) == ("to_row", "orm.agc")
    attributes = [("orm.agc", 1, 13, "attribute", None), ("orm.agc", 4, 13, "attribute", None),
                  ("main.agc", 3, 13, "attribute", None)]
    assert places(on_group) == [("main.agc", 3, 13, "attribute", None),
                                ("main.agc", *where(DERIVING, "to_row"), "call", "main"),
                                ("orm.agc", 1, 13, "attribute", None), ("orm.agc", 4, 13, "attribute", None)]
    on_call = answer(("main.agc", where(DERIVING, "row_schema")), cwd=deriving)
    assert on_call["definition"]["name"] == "row_schema"
    assert sorted(places(on_call)) == sorted(attributes + [("main.agc", *where(DERIVING, "row_schema"), "call",
                                                            "main")])


def test_a_group_of_std_derive_in_an_attribute_is_a_use_of_its_function(deriving):
    found = answer(("main.agc", where(DERIVING, "key")), cwd=deriving)
    assert (found["definition"]["name"], found["definition"]["module"]) == ("key", "std/derive.agc")
    assert ("main.agc", *where(DERIVING, "key"), "attribute", None) in places(found)


def test_a_group_of_a_module_block_and_a_derivation_argument_are_uses_of_their_functions(tmp_path):
    """The same answer from the group in the block, from its `@Derivation` and from `Shapes.lines` at the top."""
    (tmp_path / "main.agc").write_text(BLOCKS, encoding="utf-8")
    lines = [("main.agc", 2, 11, "attribute", None), ("main.agc", 7, 15, "attribute", None),
             ("main.agc", 11, 16, "attribute", None), ("main.agc", *where(BLOCKS, "to_lines +"), "call", "main"),
             ("main.agc", *where(BLOCKS, "to_lines + to"), "call", "main")]
    for needle, nth in [("(lines", 1), ("(lines", 2), (".lines", 1)]:
        found = answer(("main.agc", where(BLOCKS, needle, 1, nth)), cwd=tmp_path)
        assert (found["definition"]["name"], places(found)) == ("to_lines", lines), needle
    row = answer(("main.agc", where(BLOCKS, "(row", 1)), cwd=tmp_path)
    assert (row["definition"]["name"], places(row)) == ("to_row", [("main.agc", 16, 13, "attribute", None),
                                                                     ("main.agc", *where(BLOCKS, "to_row(1"), "call",
                                                                      "main")])
