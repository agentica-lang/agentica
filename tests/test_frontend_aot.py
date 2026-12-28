"""Which functions marked @Native(pure) can be C (compiler/aot): those that fit, and the refusals with place and reason.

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
