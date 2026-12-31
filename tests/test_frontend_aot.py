"""Which functions marked @Native(pure) can be C (compiler/aot): those that fit, and the refusals with place and reason;
and the C itself, as text (tests/test_aot.py runs it).

compiler/aot/aot.agc prints both. The goldens are in tests/fixtures/frontend/aot/ (tools/refreeze.py rewrites them).
"""
import re
import shutil

import pytest

from tests.agentica_test import ROOT
from tests.frontend_support import PytestStageCase, assert_goldens, fixture_goldens, fixture_roots, pytest_stage_fixtures

FIXTURES = ROOT / "tests" / "fixtures" / "frontend" / "aot"


class AotStage(PytestStageCase):
    ENTRY = "aot/aot.agc"
    STDLIB = True


_aot_stage_class, stage = pytest_stage_fixtures(AotStage, pytest)


def fitted(stage, *roots, stdlib=ROOT / "stdlib"):
    return stage.run_sections(roots, "--stdlib=%s" % stdlib, cwd=ROOT)


def written_c(stage, *roots):
    return stage.run_sections(roots, "--stdlib=%s" % (ROOT / "stdlib"), "--version=any", "--c", cwd=ROOT)


def names(output, kind):
    return re.findall(r'^%s fn\d+ "([^"]*)"' % kind, output, flags=re.MULTILINE)


def declared(source):
    return re.findall(r"^ *def ([\w?]+)", source.read_text(encoding="utf-8"), flags=re.MULTILINE)


def test_what_fits_and_what_is_refused_match_the_goldens(stage):
    roots = fixture_roots(FIXTURES)
    outputs = fitted(stage, *roots.values())
    goldens = fixture_goldens(FIXTURES, list(roots), ".aot")
    assert_goldens({name: outputs[path] for name, path in roots.items()}, goldens, "aot fixtures")
    # The fixtures' own promise, which a refreeze must not change.
    for name, kind, other in [("accepted", "fits", "refused"), ("refused", "refused", "fits")]:
        output = outputs[roots[name]]
        assert sorted(names(output, kind) + ["main"]) == sorted(declared(FIXTURES / (name + ".agc")))
        assert names(output, other) == []


def test_a_function_has_at_most_128_registers(stage):
    def program(count):
        lines = ["  v%d = n + %d" % (at, at) for at in range(count)] + ["  total = 0"]
        lines += ["  total += v%d" % at for at in range(count)] + ["  total"]
        return "@Native(pure)\ndef f(n: Int) -> Int\n%s\nend\n\ndef main() -> Void\n  puts(f(1))\nend\n" % "\n".join(lines)

    outputs = stage.run_cases({"%03d" % count: program(count) for count in range(110, 132)})
    kinds = ["fits" if names(outputs[key], "fits") else "refused" for key in sorted(outputs)]
    edge = kinds.index("refused")
    assert edge > 0 and set(kinds[edge:]) == {"refused"}
    reason = r":2:1: needs 129 registers, more than the 128 that C code can have$"
    assert re.search(reason, outputs[sorted(outputs)[edge]], flags=re.MULTILINE), outputs


def test_a_function_has_at_most_4000_instructions(stage):
    def program(count):
        return ("@Native(pure)\ndef f(n: Int) -> Int\n%s\n  n\nend\n\ndef main() -> Void\n  puts(f(1))\nend\n"
                % "\n".join(["  n = n + 1"] * count))

    # Three instructions a line and four more.
    outputs = stage.run_cases({"fits": program(1332), "refused": program(1333)})
    assert names(outputs["fits"], "fits") == ["f"]
    assert " has 4003 instructions, more than the 4000 that C code can have\n" in outputs["refused"], outputs


def test_a_function_has_fewer_reads_of_a_list(stage):
    def program(count):
        lines = ["  n = xs[n]", "  n = xs.at(n)"] * count
        return ("@Native(pure)\ndef f(xs: List[Int], n: Int) -> Int\n%s\n  n\nend\n\ndef main() -> Void\n  puts(f([0], 0))\nend\n"
                % "\n".join(lines))

    outputs = stage.run_cases({"fits": program(100), "refused": program(125)})
    assert names(outputs["fits"], "fits") == ["f"]
    assert " (each of the 250 reads of a list counts as 16), more than the 4000 that " in outputs["refused"], outputs


def test_a_loop_hides_the_constants_that_it_starts_with(stage):
    """Without that clang takes minutes for hundreds of sums (#2469)."""
    text = stage.run_cases({"loops": """\
@Native(pure)
def f(n: Int, seen: Int) -> Int
  total = 0
  limit = 1000003
  at = 2 * 30
  while at < n
    seen = at
    for i in 0...at
      total = (total + i) % limit
    end

    at += 1
  end

  total + seen
end

def main() -> Void
  puts(f(1, 2))
end
"""}, "--version=any", "--c")["loops"]
    before_each_head = [re.findall(r"&r(\d+)", lines) for lines in re.findall(r"((?:  agc_aot_hide\(&r\d+\);\n)+)L", text)]
    # total, at and two temporaries; then total and i. Not limit (3), nor the end and the step of the `for` (6 and 8).
    assert before_each_head == [["2", "4", "5", "6"], ["2", "5"]] and text.count("agc_aot_hide") == 6, text


def test_a_circle_and_the_places_that_save_have_a_limit_too(stage):
    def ring(lines):
        return "@Native(pure, file)\n\n" + "".join(
            "def %s(n: Int) -> Int\n  return n if n <= 0\n\n%s\n  %s(n - 1)\nend\n\n"
            % (name, "\n".join(["  n = n - 1"] * lines), other) for name, other in [("a", "b"), ("b", "a")]
        ) + "def main() -> Void\n  puts(a(1))\nend\n"

    def passing(places):
        return ("@Native(pure)\ndef f(n: Int) -> Int\n%s\n%s\n  %s\nend\n\ndef main() -> Void\n  puts(f(1))\nend\n"
                % ("\n".join("  v%d = n + %d" % (at, at) for at in range(60)), "\n".join(["  Task.pass()"] * places),
                   " + ".join("v%d" % at for at in range(60))))

    outputs = stage.run_cases({"ring": ring(600), "rings": ring(800), "few": passing(40), "many": passing(60)})
    assert names(outputs["ring"], "fits") == ["a", "b"] and names(outputs["few"], "fits") == ["f"]
    assert names(outputs["rings"], "refused") == ["a", "b"] and names(outputs["many"], "refused") == ["f"]
    assert len(re.findall(r": is one of 2 functions that tail-call each other and together have \d+ instructions, more than "
                          r"the 4000 that C code can have$", outputs["rings"], flags=re.MULTILINE)) == 2, outputs
    assert re.search(r": has \d+ registers to save at its loops and passes, more than the 5000 of C code$", outputs["many"],
                     flags=re.MULTILINE), outputs


def test_the_saved_registers_of_a_circle_are_those_that_its_c_writes(stage):
    def ring(loops):
        return "@Native(pure, file)\n\n" + "".join(
            "def %s(n: Int) -> Int\n  return n if n <= 0\n\n%s\n%s\n  %s(%s)\nend\n\n"
            % (name, "\n".join("  v%d = n + %d" % (at, at) for at in range(60)),
               "  while n > 5\n    n -= 1\n  end\n\n" * loops, other, " + ".join("v%d" % at for at in range(60)))
            for name, other in [("a", "b"), ("b", "a")]) + "def main() -> Void\n  puts(a(1))\nend\n"

    outputs = stage.run_cases({"fits": ring(19), "refused": ring(20)}, "--version=any", "--c")
    # 120 registers at each loop and at the start of both.
    assert len(re.findall(r"frame\[\d+\] = r", outputs["fits"])) == 2 * 120 * 20
    assert names(outputs["refused"], "entered") == []
    outputs = stage.run_cases({"refused": ring(20)})
    assert outputs["refused"].count(" together have %d registers to save " % (2 * 120 * 21)) == 2, outputs


def test_only_the_marked_member_of_a_circle_is_entered(stage):
    outputs = stage.run_cases({"circle": """\
@Native(pure)
def a(n: Int) -> Int
  return 1 if n <= 0

  b(n - 1)
end

def b(n: Int) -> Int
  return 2 if n <= 0

  a(n - 1)
end

def main() -> Void
  puts(a(1))
end
"""}, "--version=any", "--c")
    assert names(outputs["circle"], "entered") == ["a"] and names(outputs["circle"], "idle") == []
    assert re.search(r"^L0_0:;", outputs["circle"], re.M) and re.search(r"^L1_0:;", outputs["circle"], re.M), outputs


def test_only_a_marked_function_is_entered_and_also_for_the_loop_of_a_callee(stage):
    outputs = stage.run_cases({"entered": """\
def spin(n: Int) -> Int
  total = 0
  for i in 0...n
    total += i
  end

  total
end

def between(n: Int) -> Int = spin(n)

@Native(pure)
def calls(n: Int) -> Int = spin(n) + 1

@Native(pure)
def far(n: Int) -> Int = between(n) + 1

@Native(pure)
def plain(n: Int) -> Int = n + 1

def main() -> Void
  puts(calls(1) + far(1) + plain(1))
end
"""}, "--version=any", "--c")
    output = outputs["entered"]
    assert names(output, "entered") == ["calls", "far"] and names(output, "idle") == ["plain"]
    assert "sizeof(agc_aot_value), 2,\n" in output


def test_a_program_with_no_mark_gives_nothing(stage):
    outputs = stage.run_cases({"none": "def f(n: Int) -> Int = n\n\ndef main() -> Void\n  puts(f(3))\nend\n"})
    assert outputs["none"] == "\n"


def test_a_marked_std_module_is_told_by_its_file(stage, tmp_path):
    shutil.copytree(ROOT / "stdlib", tmp_path / "stdlib")
    (tmp_path / "stdlib" / "marked.agc").write_text(
        '@Native(pure, file)\n\ndef twice(n: Int) -> Int = n * 2\n\ndef text(n: Int) -> Int = "#{n}".length\n')
    root = tmp_path / "root.agc"
    root.write_text('import Marked from "std/marked"\n\ndef main() -> Void\n'
                    "  puts(Marked.twice(1) + Marked.text(2))\nend\n")
    output = fitted(stage, str(root), stdlib=tmp_path / "stdlib")[str(root)]
    assert names(output, "fits") == ["twice"]
    assert re.search(r'^refused fn\d+ "text" at std/marked\.agc:5:27: builds a String$', output, flags=re.MULTILINE), output


def test_the_c_matches_its_golden_and_is_the_same_twice(stage):
    folder = FIXTURES.with_name("aot_c")
    roots = fixture_roots(folder)
    outputs = written_c(stage, *roots.values())
    # The fingerprint changes with every change of the bytecode; tests/test_aot.py checks it.
    shown = {name: re.sub(r"^  \{\d+(, \d+){31}\},$", "  {FINGERPRINT},", outputs[path], flags=re.MULTILINE)
             for name, path in roots.items()}
    assert_goldens(shown, fixture_goldens(folder, list(roots), ".aot"), "C fixtures")
    assert written_c(stage, *roots.values()) == outputs


def test_every_function_has_a_c_name_of_its_own_made_of_ascii_letters_and_digits(stage):
    root = "tests/fixtures/frontend/aot/names/root.agc"
    declared = re.findall(r"^static agc_aot_status (\S+)\(.*\);$", written_c(stage, root)[root], flags=re.MULTILINE)
    assert len(set(declared)) == len(declared) == 7, declared
    assert all(re.fullmatch(r"f[0-9]+_[A-Za-z0-9_]{1,40}", name) for name in declared), declared


def test_no_text_of_the_program_is_in_the_c(stage, tmp_path):
    (tmp_path / "evil #x.agc").write_text(
        "# */ #error comment\n@Native(pure, file)\n\n## */ #error doc\ndef int(static: Int) -> Int\n"
        "  return 1 if static <= 0\n\n  int(static - 1)\nend\n\n"
        'def text(n: Int) -> String = "*/ #error \\" \\\\ ??/"\n\ndef main() -> Void\n  puts(int(1))\n  puts(text(1))\nend\n')
    root = str(tmp_path / "evil #x.agc")
    output = written_c(stage, root)[root]
    assert names(output, "entered") == ["int"]
    text = output[output.index("#define"):]
    assert not re.search(r"\*/|#error|\?\?|evil|\bstatic -|\bint\(", text), text
