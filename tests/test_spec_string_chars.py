"""`s.each_char` and `s.chars`, Ruby's String#each_char and String#chars, through the product CLI: the type rules, the
help that points a `for` over a String at them, and the characters against Python's own `list(str)` as the peer.
"""

import json
import time

import pytest

from tests.agentica_test import cli, run
from tests.spec_support import assert_rule

MAIN = "def main() -> Void\n"

RULES = [
    # each_char takes a block of one String and gives nothing; chars gives a List[String] that for iterates.
    (
        MAIN + '  s = "héllo"\n'
        "  s.each_char do |c| puts(c) end\n"
        "  String.each_char(s) do |c| puts(c.length) end\n"
        "  parts: List[String] = s.chars\n"
        "  for c in s.chars\n    puts(c)\n  end\n"
        "  puts(String.chars(s).size + parts.size)\nend\n",
        None,
        None,
    ),
    # The block takes a String, and each_char gives nothing.
    (MAIN + '  "ab".each_char do |c: Int| puts(c) end\nend\n', "CHECK-TYPE-MISMATCH", None),
    (MAIN + '  n: Int = "ab".each_char do |c| puts(c) end\nend\n', "CHECK-VOID-VALUE", None),
    (MAIN + '  "ab".each_char do |a, b| puts(a) end\nend\n', "CHECK-ARITY", None),
    # A String itself stays out of for, as in Ruby.
    (MAIN + '  for c in "abc"\n    puts(c)\n  end\nend\n', "CHECK-NOT-A-LIST", 'for c in "abc"\n    puts(c)\n  end\n'),
]


@pytest.mark.parametrize(("program", "code", "text"), RULES)
def test_string_chars_rules(agentica_check, program, code, text):
    assert_rule(agentica_check(program), program, code, text)


def test_a_for_over_a_string_points_at_each_char_and_chars(tmp_path):
    path = tmp_path / "for.agc"
    path.write_text(MAIN + '  for c in "abc"\n    puts(c)\n  end\nend\n', encoding="utf-8")
    result = run(cli() + ["--json", "check", str(path)])
    found = json.loads(result.stdout or result.stderr)
    assert found["code"] == "CHECK-NOT-A-LIST"
    assert "each_char" in found["help"] and "chars" in found["help"]


# The last text crosses the slices of 1024 characters that each_char reads at a time.
TEXTS = ["", "a", "hello", "héllo", "😀", "a😀b", "e\u0301", "日本語", "x\ty\n", "🇪🇸!", "é" * 1023 + "😀b"]


def test_each_char_and_chars_match_python(tmp_path):
    # each_char prints each character as it visits it; then chars, length and at must agree on them.
    lines = []
    for text in TEXTS:
        lines.append(f"  s = {json.dumps(text, ensure_ascii=False)}")
        lines.append("  s.each_char do |c| puts(c.inspect) end")
        lines.append("  parts = s.chars")
        lines.append("  same = parts.size == s.length")
        lines.append("  for i in 0...s.length")
        lines.append("    same = same and parts[i] == s.at(i)")
        lines.append("  end")
        lines.append('  puts("#{parts.size} #{same}")')
    path = tmp_path / "chars.agc"
    path.write_text(MAIN + "\n".join(lines) + "\nend\n", encoding="utf-8")
    result = run(cli() + [str(path)])
    assert result.code == 0, result.stderr
    expected = []
    for text in TEXTS:
        expected += [json.dumps(c, ensure_ascii=False) for c in text]
        expected.append(f"{len(text)} true")
    assert result.stdout.splitlines() == expected


@pytest.mark.slow
def test_each_char_stays_linear_when_the_block_reads_another_string(tmp_path):
    # c.at(0) moves the task's UTF-8 cursor off s at every character. A quadratic each_char takes about 14 times as
    # long on 4 times the text; a linear one about 4 times.
    def seconds(count):
        path = tmp_path / ("long-%d.agc" % count)
        path.write_text(MAIN + f'  s = "é" * {count}\n  s.each_char do |c| _ = c.at(0) end\n  puts(s.length)\nend\n',
                        encoding="utf-8")
        start = time.monotonic()
        result = run(cli() + [str(path)])
        assert result.stdout == "%d\n" % count, result.stderr
        return time.monotonic() - start

    assert seconds(4_000_000) < 8 * seconds(1_000_000)
