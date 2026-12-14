"""The Agentica parser (compiler/syntax/parse.agc) against the frozen output of the original parser.

This module compares the Agentica parser with what the original parser printed once for the same inputs (frozen in
tests/fixtures/frontend/frozen/; tools/refreeze.py rewrites them from the Agentica stages): the corpus
(examples/, stdlib/ and tests/fixtures/vm/ as they were at the freeze), 300 generated inputs, the nesting limit, large
files, the numbering of node ids and a file with invalid UTF-8. Inputs that are a formula are rebuilt here; the
manifests hold their hashes.
"""
import re
import time

import pytest

from tests.agentica_test import FIXTURES, ROOT, scaled, timeout
from tests.frontend_support import (
    FROZEN, PytestStageCase, assert_golden, assert_goldens, assert_manifest, fixture_pairs, load_corpus, load_json,
    pytest_stage_fixtures, write_files)

NESTING_LIMIT = 1000
PARSER_FIXTURES = FIXTURES / "frontend" / "parser"

def function_body(body):
    return "def main() -> Void\n" + body + "end\n\n"


def key_of(name):
    return name.replace(" ", "-")


def nesting_shapes(count):
    """(name, program) for each shape nested `count` deep."""
    return [
        ("parentheses", function_body("  x = " + "(" * count + "1" + ")" * count + "\n")),
        ("prefix operators", function_body("  x = " + "- " * count + "1\n")),
        ("calls", function_body("  x = " + "f(" * count + "1" + ")" * count + "\n")),
        ("lists", function_body("  x = " + "[" * count + "1" + "]" * count + "\n")),
        ("if statements", function_body("if x\n" * count + "puts(1)\n" + "end\n" * count)),
        ("blocks", function_body("xs.each do |x|\n" * count + "puts(1)\n" + "end\n" * count)),
        ("types", "def f(a: " + "List[" * count + "Int" + "]" * count + ") -> Void\nend\n\n"),
        ("binary chain", function_body("  x = 1" + " + 1" * count + "\n")),
        ("mixed chain", function_body("  x = 1 * 1 or 1" + " + 1" * count + " < 1 and (1" + " * 1" * count + ")\n")),
        ("field chain", function_body("  x = a" + ".b" * count + "\n")),
        ("pipe chain", function_body("  x = a" + " |> f()" * count + "\n")),
        ("interpolations", function_body("  x = " + '"#{' * count + "1" + '}"' * count + "\n")),
    ]


def deepest_legal(shape):
    """The levels of a shape that still parse, as far as the tested sizes (300, 900, 1001, 3000) can tell.

    A shape costs one counted level per level written (the exact edge is a few levels under the limit, which the
    boundary cases cover), except a do block: its statement, expression, `.each` link and body each count, so only 249
    fit.
    """
    return 249 if shape == "blocks" else NESTING_LIMIT


def limit_shapes():
    """(name, legal count, builder): chains, prefix operators and nested chains at the limit and one past it."""
    return [
        ("mixed", 998, lambda n: function_body("  y = x * x" + " + x" * n + "\n")),
        ("prefix", 998, lambda n: function_body("  y = " + "- " * n + "x\n")),
        ("field", 998, lambda n: function_body("  y = x" + ".b" * n + "\n")),
        ("method", 997, lambda n: function_body("  y = x" + ".f(1)" * n + "\n")),
        ("nested", 988, lambda n: function_body("  y = x + (x + (x + (x + (x + (x" + " + x" * n + ")))))\n")),
    ]


def large_files():
    return {
        "statements": function_body("  x = f(1, 2) + 3\n" * 10000),
        "items": function_body("  x = [" + "1, " * 20000 + "1]\n"),
        "branches": function_body("  if x\n  end\n" + "  if x\n    y = 1\n  elsif x\n    y = 2\n  end\n" * 3000),
        "flat": "".join("def f%d(a: Int) -> Int\n  return a + %d\nend\n\n" % (n, n) for n in range(400)),
    }


def is_too_deep(text):
    return text.startswith("ERROR PARSE-TOO-DEEP")


class ParserStage(PytestStageCase):
    ENTRY = "syntax/parse.agc"

    def parse_cases(self, cases, *before, flags=()):
        directory = self.temp_dir()
        write_files(directory, {key + ".agc": text for key, text in cases.items()})
        outputs = self.run_sections(sorted(key + ".agc" for key in cases), *before, flags=flags, cwd=directory)
        return {key: outputs[key + ".agc"] for key in cases}

    def check_cases(self, cases, manifest):
        outputs = self.parse_cases(cases)
        assert_manifest(outputs, manifest, cases)
        return outputs


_parser_stage_class, stage = pytest_stage_fixtures(ParserStage, pytest)


def test_every_input_has_a_golden_and_no_golden_is_left_over():
    fixture_pairs(PARSER_FIXTURES, ".input", ".ast")


def test_the_parser_matches_the_goldens_of_the_fixtures(stage):
    pairs = fixture_pairs(PARSER_FIXTURES, ".input", ".ast")
    outputs = stage.run_sections(["tests/fixtures/frontend/parser/" + name for name in pairs], cwd=ROOT)
    assert_goldens({name: outputs["tests/fixtures/frontend/parser/" + name] for name in pairs}, pairs,
                   "parser fixtures")


def test_chains_prefix_operators_and_nested_chains_are_legal_at_the_limit_and_refused_one_past_it(stage):
    # The trees of the legal cases print about 1 MB each, so the golden holds their hashes.
    cases = {}
    legal = {}
    for name, limit, build in limit_shapes():
        for count in (limit, limit + 1):
            cases["limit-%s-%d" % (name, count)] = build(count)
            legal["limit-%s-%d" % (name, count)] = count == limit
    outputs = stage.check_cases(cases, "parser/limits.sha256")
    for key, is_legal in legal.items():
        assert outputs[key].startswith("program ") == is_legal, key


def test_the_first_node_id_can_be_chosen_so_modules_can_share_one_numbering(stage):
    path = "tests/fixtures/frontend/parser/synthetic.input"
    shifted = stage.run_sections([path], "--first-id=1000")
    assert_golden(shifted[path], FROZEN / "parser" / "first-id.expected")
    assert " #1000 " in shifted[path]


def test_a_second_file_continues_the_numbering_from_the_next_free_id_of_the_first(stage):
    first = "tests/fixtures/frontend/parser/hello.input"
    second = "tests/fixtures/frontend/parser/synthetic.input"
    continued = stage.run_sections([first, second], "--continue")
    assert_golden(continued[first], PARSER_FIXTURES / "hello.ast")
    assert_golden(continued[second], FROZEN / "parser" / "continue-synthetic.expected")


def printed_ids(text):
    return sorted({int(found) for found in re.findall(r" #(\d+) ", text)})


def numbered_in_order(text):
    """The text form of a tree with its printed ids replaced by 0, 1, ... in their order."""
    fresh = {old: rank for rank, old in enumerate(printed_ids(text))}
    return re.sub(r" #(\d+) ", lambda match: " #%d " % fresh[int(match.group(1))], text)


def without_next_id(text):
    """The text form of a copy without its `next-id=` line, and that id (None after an error)."""
    found = re.search(r"^next-id=(\d+)\n?", text, re.M)
    if found is None:
        return text, None
    return text[:found.start()] + text[found.end():], int(found.group(1))


def test_a_copy_of_the_tree_has_the_same_nodes_and_spans_with_fresh_ids_in_the_same_order(stage):
    paths = ["tests/fixtures/frontend/parser/" + name for name in fixture_pairs(PARSER_FIXTURES, ".input", ".ast")]
    copies = {path: without_next_id(text) for path, text in stage.run_sections(paths, "--copy=1000", cwd=ROOT).items()}
    copied = {path: text for path, (text, _) in copies.items()}
    shifted = stage.run_sections(paths, "--first-id=1000", cwd=ROOT)
    assert {path: numbered_in_order(text) for path, text in copied.items()} == {
        path: numbered_in_order(text) for path, text in shifted.items()}
    # A copy numbers without gaps, and its Program has the last id; the parser leaves a gap in an extern record. A
    # file whose parse has no gap prints that parse from the first id of the copy.
    for path, (text, next_id) in copies.items():
        ids = printed_ids(text)
        assert (next_id is None) == (not ids), path
        assert not ids or (ids[0] >= 1000 and next_id == ids[-1] + 1), path
    whole = [path for path, text in shifted.items()
             if (ids := printed_ids(text)) and ids == list(range(1000, 1000 + len(ids)))]
    assert len(whole) > 20
    assert {path: copied[path] for path in whole} == {path: shifted[path] for path in whole}


@pytest.mark.slow
@timeout(1800)
def test_corpus(stage):
    files = {path: text for path, text in load_corpus("examples", "stdlib", "fixtures").items()
             if path.startswith(("examples/", "stdlib/", "tests/fixtures/vm/"))}
    directory = stage.temp_dir()
    write_files(directory, files)
    outputs = stage.run_sections(sorted(files), cwd=directory)
    assert_manifest(outputs, "parser/corpus.sha256", files)


@pytest.mark.slow
@timeout(1800)
def test_300_generated_inputs(stage):
    cases = {"case-%d" % n: text for n, text in enumerate(load_json("parser/generated.json"))}
    outputs = stage.check_cases(cases, "parser/generated.sha256")
    errors = sum(1 for text in outputs.values() if text.startswith("ERROR"))
    assert 30 < errors < 270, "%d of 300 generated inputs are errors" % errors


@pytest.mark.slow
@timeout(1800)
def test_the_nesting_limit_falls_at_the_same_token_in_both_parsers(stage):
    cases = {}
    for count in range(NESTING_LIMIT - 5, NESTING_LIMIT + 4):
        for name, text in nesting_shapes(count):
            if name in ("parentheses", "types", "binary chain", "mixed chain"):
                cases["boundary-%s-%d" % (key_of(name), count)] = text
    outputs = stage.check_cases(cases, "parser/boundary.sha256")
    results = {is_too_deep(text) for text in outputs.values()}
    assert results == {True, False}, "the boundary cases cross the limit"


@pytest.mark.slow
@timeout(1800)
def test_nesting_far_below_and_above_the_limit_gives_the_same_tree_or_the_same_too_deep(stage):
    cases = {}
    deep = {}
    for count in (300, 900, NESTING_LIMIT + 1, 3000):
        for name, text in nesting_shapes(count):
            key = "nest-%s-%d" % (key_of(name), count)
            cases[key] = text
            deep[key] = count > deepest_legal(name)
    outputs = stage.check_cases(cases, "parser/nesting.sha256")
    for key, expected in deep.items():
        assert is_too_deep(outputs[key]) == expected, key


@pytest.mark.slow
@timeout(1800)
def test_a_large_file_parses_in_linear_time(stage):
    started = time.monotonic()
    stage.check_cases(large_files(), "parser/large.sha256")
    assert time.monotonic() - started < scaled(60)
