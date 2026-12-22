"""docs/vm/18-bytecode-format.md against vm/: opcodes, versions, kinds, limits and the builtins of the `core` profile."""
import re

from tests.agentica_test import ROOT

DOC = (ROOT / "docs" / "vm" / "18-bytecode-format.md").read_text(encoding="utf-8")
HEADER = (ROOT / "vm" / "value.h").read_text(encoding="utf-8")
LOADER = (ROOT / "vm" / "loader.c").read_text(encoding="utf-8")


def doc_block(heading):
    """The first ```text block after the heading line that starts with `heading`."""
    start = DOC.index(heading)
    first = DOC.index("```text\n", start) + len("```text\n")
    return DOC[first:DOC.index("```", first)]


def test_every_opcode_has_its_row_in_the_doc():
    body = re.search(r"typedef enum \{([^}]*)\} agc_opcode;", HEADER).group(1)
    names = [name for name in re.findall(r"\bAGC_OP_([A-Z_]+)\b", body) if name != "COUNT"]
    rows = re.findall(r"^[ \t]*(\d+)[ \t]+([A-Z_]+)[ \t]", doc_block("#### 18.4.2"), re.M)
    assert names and rows
    assert [(int(number), name) for number, name in rows] == list(enumerate(names))


def test_doc_names_the_format_version():
    version = re.search(r"#define AGC_FORMAT_VERSION (\d+)", HEADER).group(1)
    stated = re.search(r"^- \*\*The format version\*\*.*?It is (\d+)\.", DOC, re.S | re.M).group(1)
    assert stated == version


def test_doc_states_the_limits_and_kinds_of_the_code():
    for name, text in (("AGC_DEFAULT_DEPTH", "10,000"), ("AGC_DEPTH_LIMIT", "1,000,000"), ("AGC_MAX_TYPES", "65,535"), ("AGC_MAX_GLOBALS", "65,535"),
                       ("AGC_MAX_TYPE_DEPTH", "1,024"), ("AGC_TURN_STEPS", "2,000"), ("AGC_MAX_MAP_CHUNK", "255")):
        value = re.search(r"#define %s (\d+)" % name, HEADER).group(1)
        assert int(value) == int(text.replace(",", "")), name
        assert text in DOC, name
    kinds = re.search(r"AGC_TYPE_INT, AGC_TYPE_FLOAT.*?AGC_TYPE_INT_MAP", HEADER, re.S).group(0)
    assert len(re.findall(r"AGC_TYPE_[A-Z0-9_]+", kinds)) == 22
    assert re.findall(r"^\| (\d+) \| Map with Int keys \|", DOC, re.M) == ["21"]
    switch = LOADER[LOADER.index("switch (kind) {"):LOADER.index("unsupported constant kind")]
    constants = [int(kind) for kind in re.findall(r"case (\d+):", switch)]
    assert constants == list(range(10))
    assert re.findall(r"^\| (\d) \| ", doc_table("Each constant is a"), re.M) == [str(k) for k in constants]


def doc_table(start):
    text = DOC[DOC.index(start):]
    return text[:text.index("\n\n", text.index("|---"))]


def test_core_profile_builtins_exist_in_the_c_tables():
    known = set()
    for path in (ROOT / "vm").glob("*.c"):
        for table in re.findall(r"const agc_builtin \w+\[\] = \{(.*?)\n\};", path.read_text(encoding="utf-8"), re.S):
            known |= {(name, int(arity)) for name, arity in re.findall(r'\{"([^"]+)", (\d+), ', table)}
    pairs = [word.rsplit("/", 1) for word in doc_block("#### 18.5.1").split() if re.search(r"/\d+$", word)]
    assert len(pairs) == 162
    assert len(set(map(tuple, pairs))) == len(pairs)
    assert [word for word, arity in pairs if (word, int(arity)) not in known] == []
    assert [word for word, _ in pairs if word.startswith("__")] == ["__fail_arg"]
