"""An edit of a module makes `agentica check` look again at its importers only when it changes what they can see of it
(issue #2402, compiler/modules/interface.agc).

EDITS has, for each thing that the check of an importer reads of a module, an edit of the module alone after which a
file that nobody touched must fail. The run that keeps its cache must answer, byte for byte, what a run with
`--no-cache` answers, after each edit alone and after any mix of them. That an edit of a body leaves the importers
alone is counted in VM steps.
"""
import json
import random

import pytest

from tests.test_check_groups import ask, steps, wide
from tests.test_cli_check import lay_out

LOW = '''import Deep from "deep"
import {spare} from "pick_a"

COUNT = 5
LIMIT = 9
PAUSE = WAIT
TABLE = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
TEXT = <<~TEXT
  # {COUNT}
  end
TEXT

@Derive(Deep.total)
struct Bag[A]
  a: A
end

@Derive(Deep.total)
struct Box[A]
  a: A
end

@Derive(key)
struct Crate[T]
  value: T
end

struct Item
  name: String
  count: Int = 1
end

enum Pick
  One(Int)
  Two
end

type Id = Int

def plain(n: Int, more: Int = 1) -> Int
  tidy(n) + more
end

def named(id: Id) -> Id = id

def spared() -> Int = spare()

def doubled(n: Int, by: Int = LIMIT) -> Int = tidy(n) * by

def sized[T](value: T) -> Int = [value].size + once(COUNT)

def trimmed(n: Int) -> Int = trim(n) + (n |> trim()) + [n].map(&trim).size

def labelled[T](value: T) -> String = Crate(value: value) |> key()

private

WAIT = 1000

# Trims nothing.
def tidy(n: Int) -> Int
  n
end

def key[T](crate: Crate[T]) -> String
  "crate #{[crate.value].size}"
end

# Only `trimmed` names it, so no stub has it.
def trim(n: Int) -> Int
  n
end

def last() -> Int = 1

def once(n: Int) -> Int = (
  tidy(n)
)
'''

GENERIC = '''def coded[T](value: T) -> String
  packed(value)
end

def fields[T](value: T) -> String
  out: List[String] = []
  comptime for field in T.members
    out = out.push(shown(value[field]))
  end

  out.join(",")
end

private

def packed[T](value: T) -> String
  held = [value]
  held.size.to_s
end

def shown(n: Int) -> String
  "#{n}"
end
'''

# The files of the project. Each `use_*.agc` reads one thing of low.agc, directly or through mid.agc, and nothing else.
FILES = {
    "agentica.toml": 'name = "layers"\n\n[style]\nmax_line_width = 100\nblank_line_after_end = true\n',
    "low.agc": LOW,
    "generic.agc": GENERIC,
    "deep.agc": "@Derivation(total)\ndef total[T](value: T) -> Int\n  sum = 0\n  comptime for field in T.members\n"
                "    sum += value[field].size\n  end\n\n  sum\nend\n",
    "pick_a.agc": "type Out = Int\n\ndef spare() -> Out = 1\n",
    "pick_b.agc": 'type Out = String\n\ndef spare() -> Out = "b"\n',
    "marked.agc": "def first() -> Int\n  1\nend\n\ndef second() -> Int\n  2\nend\n",
    "types.agc": "type One = Int\n\ntype Two = Int\n",
    "block.agc": "module Block\n  def inner(n: Int) -> Int\n    n\n  end\nend\n",
    "native.agc": 'extern module "demo"\n  def add(a: Int, b: Int) -> Int\nend\n',
    "host.agc": "host module Panel\n  def show(text: String) -> Void\nend\n\n"
                "def panel(text: String) -> Void\n  Panel.show(text)\nend\n",
    "mid.agc": 'import Chosen from "pick_a"\nimport Low from "low"\n\nexport Low.plain\n\n'
               "def item() -> Low.Item\n  Low.Item(name: \"a\")\nend\n\ndef chosen() -> Chosen.Out\n  Chosen.spare()\nend\n",
    "use_plain.agc": 'import {plain as simple} from "low"\n\ndef a() -> Int = simple(1)\n',
    "use_facade.agc": 'import Mid from "mid"\n\ndef a() -> Int = Mid.plain(1)\n',
    "use_chosen.agc": 'import Mid from "mid"\n\ndef a() -> Int = Mid.chosen()\n',
    "use_kept.agc": 'import Types from "types"\n\ndef a() -> Types.Two = 1\n',
    "use_marked.agc": 'import Marked from "marked"\n\ndef a() -> Int = Marked.second()\n',
    "use_through.agc": 'import Mid from "mid"\n\ndef a() -> Int = Mid.item().count\n',
    "use_item.agc": 'import Low from "low"\n\ndef a() -> Low.Item = Low.Item(name: "a")\n',
    "use_enum.agc": 'import Low from "low"\n\ndef a(pick: Low.Pick) -> Int\n  case pick\n    Low.Pick.One(n) -> n\n'
                    "    Low.Pick.Two -> 2\n  end\nend\n",
    "use_alias.agc": 'import Low from "low"\n\ndef a() -> Int = Low.named(1)\n',
    "use_line.agc": 'import Low from "low"\n\ndef a() -> Int = Low.doubled(Low.sized("a"))\n',
    "secret.agc": "struct Secret\n  id: Int\n\n  private\n\n  code: Int\nend\n\n"
                  "def make(id: Int) -> Secret = Secret(id: id, code: 2)\n",
    "use_pipe.agc": 'import Low from "low"\nimport Secret from "secret"\n\n'
                    "def a() -> String = Low.labelled(Secret.make(1))\n",
    "use_type.agc": 'import Low from "low"\n\ndef a() -> Int = Low.COUNT\n',
    "use_table.agc": 'import Low from "low"\n\ndef a() -> List[Int] = Low.TABLE\n',
    "use_default.agc": 'import Low from "low"\n\ndef a(n: Int = Low.LIMIT) -> Int = n\n',
    "use_text.agc": 'import Low from "low"\n\ndef a(text: String = Low.TEXT) -> String = text\n',
    "use_pause.agc": 'import Low from "low"\n\ndef a() -> Void\n  Task.sleep(Low.PAUSE)\nend\n',
    "use_block.agc": 'import Block from "block"\n\ndef a() -> Int = Block.Block.inner(1)\n',
    "use_fields.agc": 'import Generic from "generic"\n\nstruct Row\n  a: Int\nend\n\ndef a() -> String = Generic.fields(Row(a: 1))\n',
    "use_coded.agc": 'import Generic from "generic"\n\nstruct Row\n  a: Fn[Int, Int]\nend\n\n'
                     "def a() -> String = Generic.coded(Row(a: ->(n) { n }))\n",
    "use_derived.agc": 'import Low from "low"\n\ndef a() -> Int = Low.Box(a: "x").total\n',
    "use_native.agc": 'import Native from "native"\n\ndef a() -> Int = Native.add(1, 2)\n',
    "use_host.agc": 'import Host from "host"\nimport Low from "low"\n\ndef a() -> Void\n'
                    "  Host.panel(Low.plain(1).to_s)\nend\n",
    "use_test.agc": 'import Low from "low"\n\ndef test_a() -> Result[Void] = Test.assert(Low.plain(1) == 2, "no")\n',
    "steps.agc": 'import Low from "low"\n\ndef a() -> Int = Low.plain(1)\n',
}

# What changes in one file, and the problem that must then be reported: in a file that nobody touched, or, for the
# last ones, in the edited file itself, which fails each file that reaches it.
EDITS = {
    "signature": ("low.agc", "def named(id: Id) -> Id", "def named(id: Bool) -> Bool", "use_alias.agc:CHECK-TYPE-MISMATCH"),
    "renamed function": ("low.agc", "def named(", "def renamed(", "use_alias.agc:CHECK-IMPORT-NAME"),
    "parameter default": ("low.agc", "more: Int = 1)", "more: Int)", "use_plain.agc:CHECK-ARITY"),
    "default, read by a test file": ("low.agc", "more: Int = 1)", "more: Int)", "use_test.agc:CHECK-ARITY"),
    "default, read by a step program": ("low.agc", "more: Int = 1)", "more: Int)", "steps.agc:CHECK-ARITY"),
    "default, through a re-export": ("low.agc", "more: Int = 1)", "more: Int)", "use_facade.agc:CHECK-ARITY"),
    "re-export": ("mid.agc", "export Low.plain\n\n", "", "use_facade.agc:CHECK-IMPORT-NAME"),
    "private mark": ("types.agc", "\ntype Two", "\nprivate\n\ntype Two", "use_kept.agc:CHECK-IMPORT-NAME"),
    "private mark, of a function": ("marked.agc", "\ndef second", "\nprivate\n\ndef second",
                                    "use_marked.agc:CHECK-IMPORT-NAME"),
    "import line": ("mid.agc", 'Chosen from "pick_a"', 'Chosen from "pick_b"', "use_chosen.agc:CHECK-TYPE-MISMATCH"),
    "field": ("low.agc", "  count: Int = 1\n", "  total: Int = 1\n", "use_through.agc:CHECK-UNKNOWN-FIELD"),
    "field default": ("low.agc", "count: Int = 1", "count: Int", "use_item.agc:CHECK-MISSING-FIELD"),
    "private field": ("low.agc", "  name: String\n", "  name: String\n\n  private\n\n",
                      "use_through.agc:CHECK-PRIVATE-FIELD"),
    "enum entry": ("low.agc", "  Two\nend", "  Two\n  Three\nend", "use_enum.agc:CHECK-NON-EXHAUSTIVE-CASE"),
    "alias": ("low.agc", "type Id = Int", "type Id = String", "use_alias.agc:CHECK-TYPE-MISMATCH"),
    "type of a constant": ("low.agc", "COUNT = 5", 'COUNT = "5"', "use_type.agc:CHECK-TYPE-MISMATCH"),
    "type of a long constant": ("low.agc", "[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]", '["one", "two", "three", "four"]',
                                "use_table.agc:CHECK-TYPE-MISMATCH"),
    "value of a constant": ("low.agc", "LIMIT = 9", "LIMIT = 4 + 5", "use_default.agc:CHECK-DEFAULT-VALUE"),
    "text of a heredoc": ("low.agc", "# {COUNT}", "#{COUNT}", "use_text.agc:CHECK-DEFAULT-VALUE"),
    "value of a private constant": ("low.agc", "WAIT = 1000", "WAIT = -1000", "use_pause.agc:CHECK-INVALID-DURATION"),
    "module block": ("block.agc", "def inner(n: Int) -> Int", "def inner(n: Bool) -> Bool",
                     "use_block.agc:CHECK-TYPE-MISMATCH"),
    "host module": ("pick_a.agc", "def spare", "host module Panel\n  def hide() -> Void\nend\n\ndef spare",
                    "use_host.agc:CHECK-REDEFINED-NAME"),
    "extern function": ("native.agc", "b: Int", "b: String", "use_native.agc:CHECK-TYPE-MISMATCH"),
    "template": ("generic.agc", "shown(value[field])", "shown(value[field].size)", "use_fields.agc:CHECK-UNKNOWN-METHOD"),
    "private function of a template": ("generic.agc", "def shown(n: Int)", "def shown(n: String)",
                                       "use_fields.agc:CHECK-TYPE-MISMATCH"),
    "needs of a private function": ("generic.agc", "held.size.to_s", "JSON.encode(held)",
                                    "use_coded.agc:CHECK-NOT-ENCODABLE"),
    "derivation": ("deep.agc", "value[field].size", "value[field] + 1", "use_derived.agc:CHECK-TYPE-MISMATCH"),
    "derive attribute": ("low.agc", "@Derive(Deep.total)\nstruct Box", "struct Box", "use_derived.agc:CHECK-UNKNOWN-FIELD"),
    "body": ("low.agc", "  tidy(n) + more", '  tidy(n) + "a"', "low.agc:CHECK-TYPE-MISMATCH"),
    "private body, further down": ("low.agc", "def tidy(n: Int) -> Int\n  n",
                                   "def added() -> Int\n  1\nend\n\n# x\ndef tidy(n: Int) -> Int\n  added() + 1.5",
                                   "low.agc:CHECK-TYPE-MISMATCH"),
    "one-line body": ("low.agc", "tidy(n) * by", 'tidy(n) * "a"', "low.agc:CHECK-TYPE-MISMATCH"),
    "private one-line body": ("low.agc", "(\n  tidy(n)\n)", '(\n  tidy("a")\n)', "low.agc:CHECK-TYPE-MISMATCH"),
    "private function that a one-line one pipes to": ("low.agc", '"crate #{[crate.value].size}"',
                                                      "JSON.encode([crate.value])", "use_pipe.agc:CHECK-PRIVATE-FIELD"),
    "one-line signature": ("low.agc", "def doubled(n: Int", "def doubled(n: String", "use_line.agc:CHECK-TYPE-MISMATCH"),
    "one line to many": ("low.agc", "= tidy(n) * by\n", "\n  tidy(n) * by * 1.5\nend\n", "low.agc:CHECK-TYPE-MISMATCH"),
    "unread name": ("low.agc", "  tidy(n) + more", "  extra = 1\n  tidy(n) + more", "low.agc:CHECK-UNUSED-VARIABLE"),
    "line too long": ("low.agc", "# Trims nothing.", "# " + "x" * 120, "low.agc:CHECK-LINE-TOO-LONG"),
    "blank line after end": ("deep.agc", "  end\n\n  sum", "  end\n  sum", "deep.agc:CHECK-BLANK-LINE-AFTER-END"),
}
# Edits that no importer can see, for the mixed runs.
UNSEEN = {
    "good body": ("low.agc", "  n\nend\n\ndef key", "  n + 0\nend\n\ndef key"),
    "good private function": ("low.agc", "# Trims nothing.\n", "def extra() -> Int = 1\n\n# Trims\n"),
    "good private function that no generic one calls": ("low.agc", "def trim(n: Int) -> Int\n  n\n",
                                                       "def trim(n: Int) -> Int\n  n + 0\n"),
    "good one-line body": ("low.agc", "tidy(n) * by", "last() + tidy(n) * by"),
    "good private one-line body": ("low.agc", "(\n  tidy(n)\n)", "last()"),
    "good private function that a one-line one pipes to": ("low.agc", '"crate #{', '"a crate #{'),
    "importer of a one-line pipe": ("use_pipe.agc", "make(1)", "make(3)"),
    "body of the middle module": ("mid.agc", 'Low.Item(name: "a")', 'Low.Item(name: "b")'),
    "body of a template": ("generic.agc", 'out.join(",")', 'out.join(";")'),
}


def alike(root, *names):
    """The files that fail in a run over `names` that keeps its cache, as `file:code` of each problem, after asserting
    that a run without the cache gives the same bytes."""
    kept, off = (ask(root, "kept", *flags, "--json", "check", *names) for flags in ((), ("--no-cache",)))
    assert (kept.code, kept.stdout, kept.stderr) == (off.code, off.stdout, off.stderr)
    if kept.stderr:
        return [json.loads(kept.stderr)["code"]]
    files = json.loads(kept.stdout).get("files", [])
    return ["%s:%s" % (each["file"], each["diagnostic"]["code"]) for each in files if "diagnostic" in each]


@pytest.fixture(scope="module")
def layers(tmp_path_factory):
    root = tmp_path_factory.mktemp("layers")
    lay_out(root, FILES)
    assert alike(root, ".") == []
    return root


@pytest.mark.parametrize("name", EDITS)
def test_an_edit_that_an_importer_can_see_is_seen(layers, name):
    file, old, new, problem = EDITS[name]
    assert FILES[file].count(old) == 1
    lay_out(layers, {file: FILES[file].replace(old, new)})
    try:
        # The second run finds what the first one entered in the cache about the files between.
        assert problem in alike(layers, ".") and problem in alike(layers, ".")
    finally:
        lay_out(layers, {file: FILES[file]})
    assert alike(layers, ".") == []


def test_a_body_that_passed_with_another_import_is_checked_with_the_present_one(tmp_path):
    """The entry of mid.agc is for its text and vouches for the other low.agc, and up.agc passed with this one."""
    low, mid = "def low(%s) -> Int = 1\n", 'import Low from "low"\n\ndef mid() -> Int = Low.low(%s)\n'
    lay_out(tmp_path, {"low.agc": low % "", "mid.agc": mid % "",
                       "up.agc": 'import Mid from "mid"\n\ndef up() -> Int = Mid.mid()\n'})
    assert alike(tmp_path, ".") == []
    lay_out(tmp_path, {"low.agc": low % "_: Int", "mid.agc": mid % "1"})
    assert alike(tmp_path, "low.agc", "mid.agc") == []
    lay_out(tmp_path, {"low.agc": low % ""})
    assert alike(tmp_path, "up.agc") == ["CHECK-ARITY"]
    assert alike(tmp_path, ".") == ["mid.agc:CHECK-ARITY"]


def mixed(root, seed, steps):
    """The number of runs that passed and that failed over `steps` random mixes of the edits, over one cache."""
    choose = random.Random(seed)
    edits = [edit[:3] for edit in (*EDITS.values(), *UNSEEN.values())]
    names = [name for name in FILES if name.endswith(".agc")]
    lay_out(root, FILES)
    made, counts = [], [0, 0]
    for _ in range(steps):
        given = ["."] if choose.random() < 0.6 else choose.sample(names, choose.randint(1, 4))
        counts[bool(alike(root, *given))] += 1
        made = [edit for edit in made if choose.random() < 0.4]
        made += choose.sample(edits, choose.choice([0, 1, 1, 2, 3]))
        texts = dict(FILES)
        for file, old, new in made:
            texts[file] = texts[file].replace(old, new, 1)
        lay_out(root, texts)
    return counts


@pytest.mark.parametrize("seed", [1, 2])
def test_mixed_edits_answer_as_without_the_cache(tmp_path, seed):
    assert min(mixed(tmp_path, seed, 14)) > 0


@pytest.mark.slow
@pytest.mark.parametrize("seed", range(100, 130))
def test_many_mixed_edits_answer_as_without_the_cache(tmp_path, seed):
    mixed(tmp_path, seed, 40)


def test_an_edit_of_a_body_does_not_check_the_importers_again(tmp_path):
    lay_out(tmp_path, {
        "low.agc": "def low(n: Int) -> Int\n  tidy(n)\nend\n\nprivate\n\ndef tidy(n: Int) -> Int = n + 1\n",
        "mid.agc": 'import Low from "low"\n\ndef mid() -> Int = Low.low(1)\n\n' + wide("g", 100),
        **{"u%d.agc" % i: 'import Mid from "mid"\n\ndef u() -> Int = Mid.mid()\n\n' + wide("f", 100)
           for i in range(4)}})
    names = ["low.agc", "mid.agc", *("u%d.agc" % i for i in range(4))]

    def edited(old, new):
        text = (tmp_path / "low.agc").read_text(encoding="utf-8")
        assert old in text
        lay_out(tmp_path, {"low.agc": text.replace(old, new)})
        return steps(tmp_path, "b", False, *names)

    first, second = (steps(tmp_path, "b", False, *names) for _ in range(2))
    seen = edited("low(n: Int)", "low(n: Int, m: Int = 1)")
    for old, new in (("n + 1", "n + 2"), ("  tidy(n)", "  tidy(m + n)"),
                     ("private\n", "private\n\n# One more.\ndef more() -> Int = 1\n")):
        assert (edited(old, new) - second) * 20 < seen - second < first
    # The importer alone, whose text did not change either.
    lay_out(tmp_path, {"low.agc": (tmp_path / "low.agc").read_text(encoding="utf-8").replace("n + 2", "n + 3")})
    assert steps(tmp_path, "b", False, "low.agc", "u1.agc") < second * 1.5


def test_a_large_module_with_a_one_line_function_is_not_parsed_again_for_an_importer(tmp_path):
    lay_out(tmp_path, {"big.agc": wide("f", 300) + "\ndef one() -> Int = tidy(1)\n\nprivate\n\n"
                                  "def tidy(n: Int) -> Int\n  n\nend\n",
                       "main.agc": 'import Big from "big"\n\ndef one() -> Int = Big.one()\n'})
    first = steps(tmp_path, "b", False, "main.agc")
    lay_out(tmp_path, {"main.agc": 'import Big from "big"\n\ndef one() -> Int = Big.one() + 1\n'})
    assert steps(tmp_path, "b", False, "main.agc") * 3 < first
