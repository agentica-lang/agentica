"""A compile that takes the code of the files that did not change from entries (compiler/app/kept_build.agc) gives the
bytes, or the problem, of a compile of the whole program.

tests/fixtures/frontend/kept/kept.agc keeps the entries in memory and compiles a program again after each edit, with
them and without. A project has slots, and an edit gives a slot another of its texts.
"""
import random
import re

import pytest

from tests.agentica_test import FIXTURES, POSIX_PYTHON, ROOT, compile_agc, host_only, scaled, start_vm
from tests.frontend_support import HERMETIC_ENVIRONMENT

LIMITS = """LONG = "<long>some bytes that are longer than a stub keeps".bytes
TEXT = "a second text that is longer than a stub keeps"
MOST = <most>
BEST = LimitsOfAProjectWithALongName()
FIRST = ConnectionState.Disconnected

struct LimitsOfAProjectWithALongName
  size: Int = 3
end

enum ConnectionState
  Disconnected
  Connected
end
"""

DEEP = """<deep_import>import Limits from "limits"

SMALL = <small>
NAMES = {"a": 1, "b": <name>}
LONGER = "a text that is longer than a stub keeps<longer>"
LEVEL = <level>
<deep_import:use>START = [LEVEL, SMALL]
SECOND = [START[0], NAMES["a"]]
ENDS = [SMALL, 4]

struct Point
<fields>
end

struct Held
  data: Bytes = Limits.LONG
  text: String = Limits.TEXT
  most: Int = Limits.MOST
  state: Limits.ConnectionState = Limits.FIRST
end

enum Shape
<variants>
end

<above># A comment.
def make(n: Int, point: Point = Point(), text: String = <default>) -> String
  "#{n} #{point.x} #{text}#{hidden(n)}"
end

def best(limits: Limits.LimitsOfAProjectWithALongName = Limits.BEST) -> Int = limits.size

def both(shape: Shape) -> Int
  case shape
    Shape.Round(size) -> size
    Shape.Flat -> <flat>
  end
end

private

<private>def hidden(n: Int, more: Int = 1) -> Int
  n + more + <hidden>
end
<style>"""

MID = """<mid_import>import Deep from "deep"
import Regex from "std/regex"

export Deep.make

<mid_import:use>TOTAL = [[Deep.START][0], Deep.ENDS]
WORDS = ["x", "y"]<words>

struct Item
  name: String
  count: Int = <count>
  shape: Optional[Deep.Point] = none
end

type Shade = Item

def shade(text: String) -> Int = JSON.decode(text, Shade).unwrap!.count

def text(n: Int) -> String
  value = Deep.make(n) + Deep.make(n, text: "b") + Deep.LONGER
  value + (n |> twice()).to_s + Deep.SMALL.to_s
end

def word?(text: String) -> Bool = Regex.match?(text, /a+b/) or other?(text)

def point() -> Deep.Point = Deep.Point(x: 1, y: 2)

def held() -> Deep.Held = Deep.Held()

def area() -> Int = Deep.best() + Deep.both(Deep.Shape.Round(3)) + Deep.both(Deep.Shape.Flat)

def read(text: String) -> Int = JSON.decode(text, Item).unwrap!.count

private

def twice(n: Int) -> Int
<twice>
end

def other?(text: String) -> Bool
  Regex.match?(text, /<regex>/i)
end
"""

USER = """import Mid from "mid"

def use() -> String = Mid.make(3)
"""

TOOLS = """import Regex from "std/regex"

def same[T](value: T) -> T = value

def count[T](value: T) -> Int
  found = 0
  comptime for field in T.members
    puts(Regex.match?(field.name, /[a-m]+/))
    found += 1
  end

  found
end

@Derivation(sized)
def member_count[T](value: T) -> Int = count(value)

def fast(n: Int) -> Int = n * 2
"""

BLOCKS = """ORIGIN = Geo.Spot(x: 0)

module Geo
  struct Spot
    x: Int
  end

  def across(spot: Spot) -> Int = spot.x + <across>
end
"""

# `outer_mid.agc` gives this file the prefix that `mid` has below `main.agc`, and `mid` has a `Shade` too.
KERNEL = """enum Shade
  Dark
  Light
end

<mark>def square(n: Int) -> Int = n * n
"""

MAIN = """<main_import>import Blocks from "blocks"
import Kernel from "kernel"
import Mid from "mid"
import Tools from "tools"
import User from "user"

<main_import:use><main:above>def main() -> Void
  puts(Blocks.Geo.across(Blocks.ORIGIN))
  puts(Mid.text(2))
  puts(Mid.word?("ab"))
  puts(Mid.held())
  puts(User.use())
  puts(Kernel.square(3) + Tools.fast(1))
<main>
end
<style:main>"""

FILES = {"limits.agc": LIMITS, "deep.agc": DEEP, "mid.agc": MID,
         "user.agc": USER, "tools.agc": TOOLS, "kernel.agc": KERNEL, "blocks.agc": BLOCKS, "main.agc": MAIN,
         "agentica.toml": 'name = "kept"\n\n[style]\nmax_line_width = 115\nblank_line_after_end = true\n',
         "extra.agc": "EXTRA = [<extra>]\n\ndef extra() -> Int = EXTRA[0]\n"}

LONG_LINE = "\n# %s\n" % ("a line that is too long " * 5)

EXTRA = 'import Extra from "extra"\n'

# The texts of each slot: the first is the one of the start. A text may break the program. A pair has the text of
# `<slot>` and that of `<slot:part>`.
SLOTS = {
    "deep_import": ["", (EXTRA, "ADDED = Extra.EXTRA\n"), ('import Regex from "std/regex"\n', "PATTERN = /d+/\n"),
                    EXTRA],
    "small": ["7", "8", '"text"'],
    "name": ["2", "3"],
    "longer": ["", " by far"],
    "level": ["1", "NAMES[\"b\"]", "SMALL", "SECOND[0]"],
    "fields": ["  x: Int = 0\n  y: Int = 1", "  y: Int = 1\n  x: Int = 0", "  x: Int = 5\n\n  y: Int = 1",
               "  x: Int = SMALL\n  y: Int = 1", "  x: Int = 0\n  y: Int = 1\n  z: List[Int] = []"],
    "variants": ["  Round(Int)\n  Flat", "  Flat\n  Round(Int)", "  Round(Int)\n  Flat\n  Other"],
    "above": ["", "# One more line.\n\n", "def one() -> Int = 1\n\n"],
    "default": ["LONGER", '"short"', '"a default that is longer than a stub keeps"'],
    "flat": ["0", "1", "missing"],
    "private": ["", "def more(n: Int) -> Int = n\n\n"],
    "hidden": ["0", "1", "NAMES[\"b\"]", '"x"'],
    "mid_import": ["", (EXTRA, "ADDED = Extra.extra\n"), (EXTRA, "ADDED = Extra.EXTRA\n"),
                   ('import HTTP from "std/http"\n', "LIMITS = HTTP.DownloadOptions(max_total_bytes: some(5))\n")],
    "words": ["", "\nLINES = [WORDS[0].upcase]", '\nLINES = ["@2::Item"]'],
    "count": ["1", "2", "Deep.SMALL"],
    "twice": ["  n * 2", "  m = n * 2\n  m", "  [n, n].sum", "  Deep.SECOND[0]", "  Deep.both(Deep.Shape.Flat) + n",
              '  "#{n}"', "  n / 0.0"],
    "regex": ["c+", "c+d", "c("],
    "mark": ["", "@Native(pure)\n", "@Native(wrong)\n"],
    "main_import": ["", (EXTRA + 'import Deep from "deep"\n', "ADDED = [Extra.EXTRA[0], Deep.SMALL]\n\n"),
                    'import Deep from "deep"\n'],
    "main": ["", "  puts(Mid.WORDS)", "  puts(Mid.TOTAL)", "  puts(Tools.same(2))",
             '  puts(Tools.count(Mid.Item(name: "a")))',
             ("  puts(Pen(size: 1).member_count)", "@Derive(Tools.sized)\nstruct Pen\n  size: Int\nend\n\n"),
             "  puts(Mid.point())",
             "  puts([3, 1, 3].uniq)", '  puts(Mid.read("{}"))', '  puts(JSON.decode("{}", Mid.Item).ok?)',
             "  puts(Mid.Item(name: \"a\"))", "  puts(Mid.area())", "  puts(Mid.hidden())", "  puts(missing)",
             "  puts(Regex.match?(\"a\", /a/))"],
    "long": ["", "0"],
    "most": ["1", "2", "[1]", "LONG"],
    "style": ["", (LONG_LINE, ""), ("", LONG_LINE), (LONG_LINE, LONG_LINE)],
    "across": ["1", "2"],
    "extra": ["1", "2", "[1]"],
}


# How many of the six files that can have an entry (limits, deep, mid, user, kernel, std/regex) an edit leaves: all of
# them when it is in the root or in a file that has none. `user` takes a default of deep through mid.
TAKEN = dict.fromkeys(("deep_import", "small", "name", "longer", "level", "fields", "variants", "above", "default"), 3)
TAKEN |= dict.fromkeys(("flat", "private", "hidden", "twice", "regex", "mark", "style"), 5)
TAKEN |= {"mid_import": 4, "words": 4, "count": 4, "long": 2, "most": 2}

# The texts that import `extra`, which an earlier one left an entry for.
WITH_EXTRA = {("mid_import", 1), ("mid_import", 2), ("main_import", 1)}

NO_LINK = "the program does not link"

# Why the program of a text is compiled whole.
WHOLE = {("deep_import", 3): NO_LINK, ("main_import", 2): NO_LINK, ("main", 12): NO_LINK,
         ("mark", 1): "a function is marked @Native"}

REJECTED = {step: "rejected CHECK-" + code for step, code in {
    ("deep_import", 3): "UNUSED-IMPORT", ("small", 2): "TYPE-MISMATCH", ("level", 3): "CONSTANT-CYCLE",
    ("variants", 2): "NON-EXHAUSTIVE-CASE", ("flat", 2): "UNKNOWN-NAME", ("hidden", 3): "TYPE-MISMATCH",
    ("mid_import", 1): "CONSTANT-EXPRESSION", ("twice", 5): "TYPE-MISMATCH", ("twice", 6): "TYPE-MISMATCH",
    ("regex", 2): "INVALID-REGEX", ("most", 2): "DEFAULT-VALUE", ("most", 3): "DEFAULT-VALUE",
    ("mark", 2): "NATIVE-MARK", ("main_import", 2): "UNUSED-IMPORT",
    ("main", 12): "IMPORT-NAME", ("main", 13): "UNKNOWN-NAME", ("main", 14): "UNKNOWN-NAME",
    ("style", 1): "LINE-TOO-LONG", ("style", 2): "LINE-TOO-LONG", ("style", 3): "LINE-TOO-LONG"}.items()}


@pytest.fixture(scope="module")
def driver(tmp_path_factory):
    return compile_agc(FIXTURES / "frontend" / "kept" / "kept.agc", tmp_path_factory.mktemp("kept") / "kept.agcb")


class Project:
    def __init__(self, folder, driver):
        self.folder = folder
        self.slots = {name: 0 for name in SLOTS}
        self.child = start_vm(driver, "stdlib", env=HERMETIC_ENVIRONMENT, cwd=ROOT, stdin=True)
        self.steps = []
        self.write()

    def write(self):
        for name, text in FILES.items():
            filled = re.sub("<([a-z_]+)(:[a-z]+)?>", self.filled, text)
            (self.folder / name).write_text(filled, encoding="utf-8")

    def filled(self, slot):
        text = SLOTS[slot[1]][self.slots[slot[1]]]
        head, used = text if isinstance(text, tuple) else (text, "")
        return used if slot[2] else head

    def ask(self, kind="run", root="main.agc"):
        """The answer of a compile (`same`, or `rejected CODE`), the files taken and why it was whole."""
        self.child.process.stdin.write(("%s %s\n" % (kind, self.folder / root)).encode())
        self.child.process.stdin.flush()
        line = self.child.next_line(timeout=scaled(60))
        found = re.fullmatch(r"(same|rejected [A-Z-]+) taken=(\d+) whole=(.*)", line)
        assert found, "%s\nafter %s" % (line, self.steps)
        return found[1], int(found[2]), found[3]

    def edit(self, slot, text):
        self.slots[slot] = text
        self.steps.append((slot, text))
        self.write()
        return self.ask()


@pytest.fixture
def project(driver, tmp_path):
    made = Project(tmp_path, driver)
    yield made
    made.child.close_stdin()
    made.child.stop()


def test_a_chain_of_edits_gives_what_a_compile_of_the_whole_program_gives(project):
    assert project.ask() == ("same", 0, "")
    assert project.ask() == ("same", 6, "")
    for slot, texts in SLOTS.items():
        for text in [*range(1, len(texts)), 0]:
            answer, taken, whole = project.edit(slot, text)
            assert whole == WHOLE.get((slot, text), ""), project.steps[-1]
            files = TAKEN.get(slot, 6) + ((slot, text) in WITH_EXTRA)
            assert taken == (0 if whole else files), project.steps[-1]
            assert answer == REJECTED.get((slot, text), "same"), project.steps[-1]
    # The constants of files that are taken, in the order that the parts give.
    project.edit("level", 1)
    assert project.edit("main", 2) == ("same", 6, "")


def test_a_bad_entry_is_not_used_and_leaves_the_program_as_it_is(project):
    project.ask()
    for damage in ("drop", "cut", "swap", "forget"):
        assert project.ask(damage) == ("same", 0, "")
        assert project.ask() == ("same", 6, "")
    # The digest is right and the compile is under way when the file is not there.
    answer, taken, whole = project.ask("forge")
    assert (answer, taken) == ("same", 0) and "a file the program does not have" in whole
    assert project.ask("loop") == ("same", 0, "a problem in a file that was not read in full")
    answer, taken, whole = project.ask("alien")
    assert (answer, taken) == ("same", 0) and "mid.agc::Shadow" in whole
    # A text like the name of a type of this program: `mid` gets no entry.
    project.edit("words", 2)
    assert project.ask() == ("same", 5, "")


SUITE = """import Mid from "mid"

def sized() -> Int = Mid.area()

def test_area() -> Result[Void]
  ok()
end
"""

OUTER = """import Main from "main"
import Middle from "folder/../<name>"
import Gap from "gap"
import Suite from "suite_test"

def main() -> Void
  puts(Gap.gap())
  Main.main()
  puts(Middle.area() + Suite.sized())
end
"""


links = host_only(not POSIX_PYTHON, "a symbolic link needs no privilege on a POSIX system")


def add_roots(project):
    for name in ("mid", "linked"):
        (project.folder / ("outer_%s.agc" % name)).write_text(OUTER.replace("<name>", name), encoding="utf-8")
    (project.folder / "folder").mkdir()
    (project.folder / "suite_test.agc").write_text(SUITE, encoding="utf-8")
    # `way/../gap.agc` is real/gap.agc, and its name with no `..` is that of the file that it imports.
    (project.folder / "real" / "sub").mkdir(parents=True)
    (project.folder / "way").symlink_to("real/sub")
    (project.folder / "gap.agc").write_text("def gap() -> Int = 7\n", encoding="utf-8")
    (project.folder / "real" / "gap.agc").write_text(
        'import Gap from "../gap"\n\ndef main() -> Void\n  puts(Gap.gap())\nend\n', encoding="utf-8")
    (project.folder / "linked.agc").symlink_to(project.folder / "mid.agc")
    (project.folder / "other.agc").symlink_to(project.folder / "main.agc")


# A file is the root of one compile and an import of another, and a path has two names.
ROOTS = [("run", "main.agc"), ("run", "outer_mid.agc"), ("run", "other.agc"), ("test", "suite_test.agc"),
         ("run", "outer_linked.agc"), ("run", "way/../gap.agc")]


@links
def test_a_file_with_two_roles_or_two_names_gives_what_a_compile_of_the_whole_program_gives(project):
    add_roots(project)
    # `outer` imports the root and the test file too, once a compile left their entries.
    for counts in ([0, 6, 6, 4, 9], [6, 9, 6, 4, 9]):
        for at, taken in enumerate(counts):
            assert project.ask(*ROOTS[at]) == ("same", taken, ""), ROOTS[at]
        assert project.ask(*ROOTS[-1]) == ("same", 0, "two files have one name")


@links
@pytest.mark.slow
@pytest.mark.parametrize("seed", range(6))
def test_random_edits_give_what_a_compile_of_the_whole_program_gives(project, seed):
    chance = random.Random(seed)
    add_roots(project)
    answers = []
    for _ in range(120):
        # A text goes back to the first one soon, so that most programs are right.
        edited = [slot for slot, text in project.slots.items() if text and chance.random() < 0.6]
        project.slots |= dict.fromkeys(edited, 0)
        for slot in chance.sample(sorted(SLOTS), chance.choice((1, 1, 2, 3))):
            project.slots[slot] = chance.randrange(len(SLOTS[slot]))
        project.steps.append({slot: text for slot, text in project.slots.items() if text})
        project.write()
        if chance.random() < 0.1:
            project.ask(chance.choice(("drop", "cut", "swap", "forge", "forget", "loop", "alien")))
        answers.append(project.ask(*chance.choice(ROOTS)))
    assert sum(answer == "same" and taken > 0 for answer, taken, _ in answers) > 20
