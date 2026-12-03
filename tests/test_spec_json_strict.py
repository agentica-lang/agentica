"""The `strict:` argument of JSON.decode and codec.decode through the product CLI: `--json check FILE`, asserting the
code and the source text the range covers, never the message. The run-time rule (an unknown key is an error with its
key path) is in the VM goldens json-strict-vectors, against a Python peer, and json-decode-strict.
"""
import pytest

from tests.spec_support import assert_rule, check_diagnostic

HEAD = """struct Server
  host: String
end

"""


def main_with(body):
    return HEAD + "def main() -> Void\n" + body + "end\n"


# (name, program, code, covered text or None). A program that checks clean has the code None.
CASES = [
    (
        "decode and codec.decode take strict: Bool, from text or a JSON.Value",
        main_with(
            "  flag = true\n"
            '  a: Result[Server] = JSON.decode("{}", Server, strict: true)\n'
            '  b: Result[List[Server]] = JSON.decode(JSON.parse("[]").unwrap!, List[Server], strict: flag)\n'
            '  c: Result[Server] = Server.codec.decode("{}", strict: false)\n'
            '  d: Result[Server] = Server.codec.decode(JSON.parse("{}").unwrap!, strict: true)\n'
            "  puts([a.ok?, b.ok?, c.ok?, d.ok?])\n"
        ),
        None,
        None,
    ),
    (
        "strict of decode is a Bool",
        main_with('  puts(JSON.decode("{}", Server, strict: 1))\n'),
        "CHECK-TYPE-MISMATCH",
        "1",
    ),
    (
        "strict of codec.decode is a Bool",
        main_with('  puts(Server.codec.decode("{}", strict: "yes"))\n'),
        "CHECK-TYPE-MISMATCH",
        '"yes"',
    ),
    (
        "schema takes no strict",
        main_with("  puts(JSON.schema(Server, strict: true))\n"),
        "CHECK-UNKNOWN-ARGUMENT",
        None,
    ),
]


@pytest.mark.parametrize("name, program, code, covers", CASES, ids=[case[0] for case in CASES])
def test_json_strict_rules(name, program, code, covers, tmp_path):
    assert_rule(check_diagnostic(program, tmp_path), program, code, covers)
