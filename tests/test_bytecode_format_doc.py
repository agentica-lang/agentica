"""docs/vm/18-bytecode-format.md against vm/: the opcode table, the format version and the builtins of the `core` profile."""
import re

from tests.agentica_test import ROOT

DOC = (ROOT / "docs" / "vm" / "18-bytecode-format.md").read_text(encoding="utf-8")
HEADER = (ROOT / "vm" / "value.h").read_text(encoding="utf-8")


def doc_block(heading):
    """The first ```text block after the heading line that starts with `heading`."""
    start = DOC.index(heading)
    first = DOC.index("```text\n", start) + len("```text\n")
    return DOC[first:DOC.index("```", first)]


def test_every_opcode_has_its_row_in_the_doc():
    enum = re.search(r"typedef enum \{(.*?)\} agc_opcode;", HEADER, re.S).group(1)
    names = [name for name in re.findall(r"\bAGC_OP_([A-Z_]+)\b", enum) if name != "COUNT"]
    rows = re.findall(r"^\s*(\d+)\s+([A-Z_]+)\s", doc_block("#### 18.4.2"), re.M)
    assert [(int(number), name) for number, name in rows] == list(enumerate(names))


def test_doc_names_the_format_version():
    version = re.search(r"#define AGC_FORMAT_VERSION (\d+)", HEADER).group(1)
    assert re.search(r"The format version\*\*.*?It is (\d+)\.", DOC, re.S).group(1) == version


def test_core_profile_builtins_exist_in_the_c_tables():
    tables = "".join(path.read_text(encoding="utf-8") for path in (ROOT / "vm").glob("*.c"))
    known = {(name, int(arity)) for name, arity in re.findall(r'\{"([^"]+)", (\d+), ', tables)}
    words = doc_block("#### 18.5.1").split()
    pairs = [word.rsplit("/", 1) for word in words if re.search(r"/\d+$", word)]
    assert len(pairs) > 100
    missing = [word for word, arity in pairs if (word, int(arity)) not in known]
    assert missing == []
