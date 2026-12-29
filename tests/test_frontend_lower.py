"""The Agentica lowering (compiler/lower/lower.agc) against the frozen output of the original lowering.

This module compares the Agentica lowering with what the original lowering printed once for the same inputs (frozen in
tests/fixtures/frontend/frozen/; tools/refreeze.py rewrites them from the Agentica stages): the corpus
(examples/ and tests/fixtures/vm/ as they were at the freeze), the programs of the cases of the old checker test, every
std/ module, the compiler, trees at the nesting limit and a program of 300 functions. Inputs that are a formula are
rebuilt here; the manifests hold their hashes.
"""
import random
import re

import pytest

from tests.agentica_test import ROOT, run_vm, scaled, timeout
from tests.frontend_cases import checked_body, lower_deep_cases, lower_generated_program, repeat
from tests.frontend_support import (
    FROZEN, HERMETIC_ENVIRONMENT, PytestStageCase, assert_golden, assert_goldens, assert_manifest, fixture_goldens,
    direct_files, fixture_roots, load_corpus, load_json, pytest_stage_fixtures, stdlib_compiler_sources, write_files)

FIXTURES = ROOT / "tests" / "fixtures" / "frontend" / "lower"

# Nested values whose type holds the type of the level below (#842): the lower stage, the checker included, costs
# about 1,600 to 2,600 steps for each level, so twice the depth costs less than 2.5 times the steps (a walk of the
# type below at each level gave 3.3 times). STEPS_PER_LEVEL is the backstop for a cost that is quadratic from the
# start. Steps, not a clock, so a loaded runner gives the same answer.
NESTINGS = {
    "some": ("", "some(", ")"),
    "list": ("", "[", "]"),
    "ok": ("", "ok(", ")"),
    "annotated": ("Optional[", "some(", ")"),
}
STEPS_PER_LEVEL = 4100


def golden_text():
    """The text of every golden of the fixtures, in name order."""
    return "".join(path.read_bytes().decode("utf-8") for path in sorted(FIXTURES.glob("*.ir")))


class LowerStage(PytestStageCase):
    ENTRY = "lower/lower.agc"
    STDLIB = True

    def lower_files(self, files):
        directory = self.temp_dir()
        write_files(directory, files)
        return self.run_sections(sorted(files), "--stdlib=%s" % self.stdlib, cwd=directory)

    def lower_corpus(self, corpus, folder, manifest, minimum):
        files = load_corpus(corpus)
        paths = direct_files(files, folder)
        assert len(paths) > minimum
        outputs = self.run_sections(paths, "--stdlib=%s" % self.stdlib, cwd=self.corpus_dir(corpus))
        assert_manifest(outputs, manifest, files)


_lower_stage_class, stage = pytest_stage_fixtures(LowerStage, pytest)


def test_every_fixture_has_a_golden_and_no_golden_is_left_over():
    fixture_goldens(FIXTURES, list(fixture_roots(FIXTURES)), ".ir")


def test_the_lowering_matches_the_goldens_of_the_fixtures(stage):
    roots = fixture_roots(FIXTURES)
    goldens = fixture_goldens(FIXTURES, list(roots), ".ir")
    outputs = stage.run_sections(list(roots.values()), "--stdlib=%s" % (ROOT / "stdlib"), cwd=ROOT)
    assert_goldens({name: outputs[path] for name, path in roots.items()}, goldens, "lowering fixtures")


def lowering_steps(stage, text):
    """The steps the lower stage takes over the program `text` (the profile total of the VM)."""
    directory = stage.temp_dir()
    write_files(directory, {"nested.agc": text})
    report = directory / "profile.trace"
    env = dict(HERMETIC_ENVIRONMENT, AGENTICA_VM_TRACE="profile", AGENTICA_VM_TRACE_FILE=str(report))
    result = run_vm(stage.bytecode, args=["--stdlib=%s" % stage.stdlib, "nested.agc"], cwd=directory, env=env,
                    timeout=scaled(600))
    assert result.code == 0, result.stdout + result.stderr
    assert re.search(r"^program ", result.stdout, flags=re.MULTILINE)
    totals = re.findall(rb"^agc-trace \S+ profile total wall_ms=[0-9]+ steps=([0-9]+) ", report.read_bytes(),
                        flags=re.MULTILINE)
    return int(totals[-1])


@pytest.mark.parametrize("kind", NESTINGS)
def test_nested_values_lower_in_a_linear_number_of_steps(stage, kind):
    annotation, opening, closing = NESTINGS[kind]

    def program(depth):
        typed = ": " + repeat(annotation, depth) + "Int" + repeat("]", depth) if annotation else ""
        return checked_body("  _y%s = %sx%s\n  puts(\"ok\")\n" % (typed, repeat(opening, depth), repeat(closing, depth)))

    half, full = lowering_steps(stage, program(450)), lowering_steps(stage, program(900))
    assert full < 2.5 * half, (half, full)
    assert full < 900 * STEPS_PER_LEVEL, full


def test_vm_builtins_of_the_lowering_tables_are_the_ones_of_the_freeze():
    # VM_BUILTINS of compiler/lower/lower_tables.agc is the table of the original lowering, frozen in
    # lower/vm-builtins.expected.
    text = (ROOT / "compiler" / "lower" / "lower_tables.agc").read_bytes().decode("utf-8")
    start = text.index("VM_BUILTINS = Set.new([")
    names = sorted(re.findall(r'"([^"]+)"', text[start:text.index("\n])", start)]))
    assert_golden("".join(name + "\n" for name in names), FROZEN / "lower" / "vm-builtins.expected")


def test_the_fixtures_lower_an_instruction_of_every_opcode_of_the_bytecode():
    seen = golden_text()
    listing = (FROZEN / "bytecode" / "opcodes.expected").read_text(encoding="utf-8")
    opcodes = [line.split(" ")[0] for line in listing.splitlines()]
    missing = [op for op in opcodes if not re.search(r"^    %s( |$)" % re.escape(op), seen, flags=re.MULTILINE)]
    assert missing == []


def test_the_fixtures_cover_chunked_literals_decodable_structs_constants_and_the_start_function():
    seen = golden_text()
    needles = ['"List.concat"', '"Map.put"', " types=[", '"<start>"', '"Task.await_result"', "tail-call", "struct-with",
               "global-set", "call-value", "range-bounds"]
    assert [needle for needle in needles if needle not in seen] == []


def test_the_examples(stage):
    stage.lower_corpus("examples", "examples", "lower/examples.sha256", 20)


@pytest.mark.slow
@timeout(1800)
def test_the_vm_fixtures(stage):
    stage.lower_corpus("fixtures", "tests/fixtures/vm", "lower/vm.sha256", 200)


@pytest.mark.slow
@timeout(1800)
def test_the_programs_of_the_cases_of_the_original_checker_tests(stage):
    programs = load_json("corpus/checker-programs.json")
    assert len(programs) > 400
    cases = {"c%d" % n: text for n, text in enumerate(programs)}
    assert_manifest(stage.run_cases(cases), "lower/programs.sha256", cases)


# What a file reads of another one: a default of a parameter and of a field (one of them names a constant), a constant
# written in place and one with a slot, an enum, a function as a value, a codec and the types of JSON targets.
USE = """
def use%(at)d(text: String) -> Int
  box = M%(at)d.Box(size: M%(at)d.STEP)
  total = M%(at)d.padded(text) + M%(at)d.LIMITS.size + box.label.length + M%(at)d.count(text)
  total += [1, 2].map(&M%(at)d.double).map { |size: Int| size + total }.sum
  total += M%(at)d.Box.codec.members.size + Pair(first: box).first.size
  if JSON.decode(text, Map[String, List[M%(at)d.Box]]).ok? or JSON.decode(text, Pair[M%(at)d.Box]).ok?
    total += 1
  end

  case M%(at)d.kind(total)
    M%(at)d.Kind.Small -> total
    M%(at)d.Kind.Big(size) -> size
  end
end
"""

# The edit of the test writes the import over the comment at the top, which is as long: the code after it keeps its place, as
# the instructions of a default have the place where it is written.
FRESH = 'import Fresh from "fresh"\n'
MODULE = """import Regex from "std/regex"

STEP = %(number)d

LABEL = "m%(number)d"

LIMITS = [STEP, 2, 3]

SIZES = LIMITS.map do |limit: Int| limit + 1 end

struct Box
  size: Int
  label: String = LABEL
end

struct Pair[T]
  first: T
end

enum Kind
  Small
  Big(Int)
end

def kind(size: Int) -> Kind
  return Kind.Small if size < SIZES[0]

  Kind.Big(size)
end

def double(size: Int) -> Int = size * 2

def padded(text: String, size: Int = STEP, kind: Kind = Kind.Small) -> Int
  return size if kind == Kind.Small

  text.length
end

def count(text: String) -> Int
  total = 0%(calls)s
  sizes = JSON.decode(text, List[Box]).unwrap_or([Box(size: 1)]).group_by do |box: Box| box.size end
  if Regex.match?(text, /m%(number)d+/)
    total += sizes.size
  end

  total
end
"""


def module_text(number, uses):
    """A file with every kind of name that the join renames; `uses` are the numbers of the files that it imports."""
    imports = "".join('import M%d from "m%d"\n' % (at, at) for at in uses)
    calls = "".join(" + use%d(text)" % at for at in uses)
    return "# %s\n" % ("-" * (len(FRESH) - 3)) + imports + MODULE % {"number": number, "calls": calls} + "".join(USE % {"at": at} for at in uses)


def parts_of(stage, directory):
    """What each module of the program gives to it (Lowering.Part), by the key of the module."""
    lines = stage.run_sections(["main.agc"], "--stdlib=%s" % (ROOT / "stdlib"), "--parts", cwd=directory)["main.agc"]
    rows = [line.split("\t") for line in lines.splitlines()]
    assert all(len(row) == 3 for row in rows), lines[:500]
    assert {reason for key, reason, _value in rows if not key.startswith("std/prelude/")} == {""}
    return {key.removeprefix("%s/" % directory): value for key, _reason, value in rows}


def linked_names(stage, directory):
    """The names of the functions `count` in the program, which start with the place of their module."""
    text = stage.run_sections(["main.agc"], "--stdlib=%s" % (ROOT / "stdlib"), cwd=directory)["main.agc"]
    return re.findall(r'^fn\d+ "(@\d+::count)"', text, flags=re.MULTILINE)


def test_what_a_module_gives_does_not_change_with_the_rest_of_the_program(stage):
    rng = random.Random(2409)
    count = 8
    files = {"m%d.agc" % at: module_text(at, sorted(rng.sample(range(at + 1, count), min(2, count - 1 - at))))
             for at in range(count)}
    files["main.agc"] = 'import M0 from "m0"\n\ndef main() -> Void\n  puts(M0.count("[]"))\nend\n'
    files["fresh.agc"] = 'import Regex from "std/regex"\n\nEXTRA = [/x+/]\n\ndef extra() -> Int = EXTRA.size\n'
    directory = stage.temp_dir()
    write_files(directory, files)
    before = parts_of(stage, directory)
    names = linked_names(stage, directory)
    reached = [name for name in files if name in before and name != "main.agc"]
    assert len(names) == len(reached) >= count / 2
    moved = []
    for name in ["m0.agc"] + rng.sample(reached[1:], 2):
        body = "  total = [1, 2].size\n  if Regex.match?(text, /y/)\n    total += 1\n  end\n\n  total += 0"
        edits = {
            "body": files[name].replace("  total = 0", body, 1),
            # A file that is new to the program moves the prefixes of those that come after it.
            "import": FRESH + files[name][len(FRESH):].replace("total = 0", "total = Fresh.extra()", 1),
        }
        for edit, text in edits.items():
            write_files(directory, {name: text})
            after = parts_of(stage, directory)
            changed = [key for key in before if after.get(key) != before[key]]
            assert changed == [name], edit
        moved.append(linked_names(stage, directory) != names)
        write_files(directory, {name: files[name]})
    assert moved[0], "the import moved no prefix"


def test_the_modules_that_a_compile_cannot_keep(stage):
    refused = {
        "examples/module-blocks.agc": "a module block",
        "examples/native_module/stats.agc": "an extern function",
        "tests/fixtures/frontend/aot/calls.agc": "a native kernel",
        "tests/fixtures/vm/comptime-fields.agc": "a comptime form",
        "tests/fixtures/vm/derivation.agc": "a derivation",
        "tests/fixtures/vm/derive-attribute-depth.agc": "a call of a template",
    }
    outputs = stage.run_sections(list(refused), "--stdlib=%s" % (ROOT / "stdlib"), "--parts", cwd=ROOT)
    assert {path: outputs[path].split("\t")[1] for path in refused} == refused


def test_a_kernel_refuses_what_it_calls_through_a_template(stage):
    files = {
        "main.agc": """import {fields} from "a"

struct Point
  x: Int
end

@Native(pure)
def hot(n: Int) -> Int = n + fields(Point(x: n))

def main() -> Void
  puts(hot(2))
end
""",
        # The kernel reaches b.agc only through the instance of this template.
        "a.agc": """import {helper} from "b"

def fields[T](value: T) -> Int
  sum = 0
  comptime for field in T.members
    sum = helper(sum + value[field].to_s.length)
  end

  sum
end
""",
        "b.agc": "def helper(n: Int) -> Int = n + 1\n",
    }
    directory = stage.temp_dir()
    write_files(directory, files)
    lines = stage.run_sections(["main.agc"], "--stdlib=%s" % (ROOT / "stdlib"), "--parts", cwd=directory)["main.agc"]
    rows = [line.split("\t") for line in lines.splitlines()]
    reasons = {row[0].rsplit("/", 1)[-1]: row[1] for row in rows if len(row) == 3}
    assert reasons == {"main.agc": "a native kernel", "a.agc": "a native kernel", "b.agc": "a native kernel"}, lines


@pytest.mark.slow
@timeout(1800)
def test_every_std_module_and_the_compiler(stage):
    wrappers, files = stdlib_compiler_sources()
    outputs = stage.run_cases(wrappers, folder="std")
    outputs.update(stage.lower_files(files))
    assert_manifest(outputs, "lower/std-compiler.sha256", dict(wrappers, **files))


@pytest.mark.slow
@timeout(1800)
def test_trees_at_the_nesting_limit_lower_to_the_same_ir_with_a_margin_of_vm_frames(stage):
    cases = {"deep-" + name: text for name, text in lower_deep_cases().items()}
    outputs = stage.run_cases(cases, folder="deep")
    assert_manifest(outputs, "lower/deep.sha256", cases)
    for key, text in outputs.items():
        assert re.search(r"^program ", text), key
    # Lowering takes up to 3 frames for each level of the tree, about 3,000 of the 10,000 at 1,000 levels. With
    # 5,000 frames used up before it starts, every case still lowers.
    burned = stage.run_cases(cases, "--burn=5000", folder="deep")
    assert burned == outputs
    # The control: with 8,000 frames used up the deepest cases must overflow, so the flag measures something.
    directory = stage.temp_dir()
    deepest = list(cases)[-3:]
    write_files(directory, {"deep/%s.agc" % key: cases[key] for key in deepest})
    result = run_vm(stage.bytecode, args=["--stdlib=%s" % stage.stdlib, "--burn=8000"]
                    + ["deep/%s.agc" % key for key in deepest],
                    cwd=directory, env=HERMETIC_ENVIRONMENT, timeout=scaled(600))
    assert "RUNTIME-STACK-OVERFLOW" in result.stdout + result.stderr


@pytest.mark.slow
@timeout(1800)
def test_a_generated_program_of_300_functions_lowers_to_the_same_ir(stage):
    cases = {"generated": lower_generated_program(300)}
    assert_manifest(stage.run_cases(cases, folder="generated"), "lower/generated.sha256", cases)
