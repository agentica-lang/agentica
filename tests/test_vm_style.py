"""Style rules of the C sources in vm/: no type definition after the first function, no prototype of a static
function, a header comment of the right length in every file, and no union zeroed with a brace initializer.
Also: the libgc messages that vm/value.c reads.

The scanner below finds the top-level declarations of a C file well enough for
these rules. It skips preprocessor lines (with continuations), comments and
string or character literals, so a brace inside any of them does not count.
"""
import re
from pathlib import Path

from tests.agentica_test import require

VM_DIR = Path(__file__).resolve().parents[1] / "vm"

# Generated tables, not hand-written C.
SKIPPED = ("unicode_data.c",)


def _vm_files(root_pattern):
    found = [p.name for p in VM_DIR.iterdir() if re.search(root_pattern, p.name)]
    found += ["jit/" + p.name for p in (VM_DIR / "jit").iterdir() if re.search(root_pattern, p.name)]
    found += ["tests/" + p.name for p in (VM_DIR / "tests").iterdir() if p.name.endswith(".c")]
    return sorted(f for f in found if f not in SKIPPED)


def vm_files():
    return _vm_files(r"[.]c$")


def header_files():
    return _vm_files(r"[.][ch]$")


def header_problems(file, text):
    is_test = file.startswith("tests/")
    low, high = (1, 4) if is_test else (3, 8)

    def legal(comment):
        return re.match(r"[\s*]*(?i:copyright|spdx|licen[sc]e)", comment) is not None

    while True:
        m = re.match(r"\s*/\*(.*?)\*/(.*)\Z", text, re.DOTALL)
        if not m:
            return ["vm/%s: no header comment: the file must start with a /* */ comment of %d to %d lines"
                    % (file, low, high)]
        if legal(m.group(1)):
            text = m.group(2)
            continue
        body = [line for line in m.group(1).split("\n") if not re.match(r"[\s*]*\Z", line)]
        if low <= len(body) <= high:
            return []
        return ["vm/%s: header comment has %d line(s) of text, want %d to %d (references/vm-c.md)"
                % (file, len(body), low, high)]


def top_level_headers(text):
    """Return [(line, header)] for each top-level function, typedef, static declaration or data definition."""
    n = len(text)
    headers = []

    def at(i):
        return text[i] if i < n else "\0"

    i, line, depth, header, start, line_start = 0, 1, 0, "", None, True
    while i < n:
        c = at(i)
        if c == "\n":
            if depth == 0:
                header += " "
            i, line, start, line_start = i + 1, line + 1, start, True
            continue
        if line_start and c == "#":
            # A directive runs to the end of its line, over backslash continuations and comments.
            j = i
            while True:
                if j >= n:
                    break
                if at(j) == "\\" and at(j + 1) == "\n":
                    j += 2
                    line += 1
                elif at(j) == "/" and at(j + 1) == "*":
                    k = j + 2
                    while k < n and not (at(k) == "*" and at(k + 1) == "/"):
                        if at(k) == "\n":
                            line += 1
                        k += 1
                    j = k + 2 if k < n else k
                elif at(j) == "\n":
                    line += 1
                    j += 1
                    break
                else:
                    j += 1
            i, line_start = j, True
            continue
        # Whitespace keeps line_start, so an indented directive is still skipped like the original scanner does.
        if not c.isspace():
            line_start = False
        if c == "/" and at(i + 1) == "/":
            while i < n and at(i) != "\n":
                i += 1
        elif c == "/" and at(i + 1) == "*":
            i += 2
            while i < n and not (at(i) == "*" and at(i + 1) == "/"):
                if at(i) == "\n":
                    line += 1
                i += 1
            i += 2
        elif c in "\"'":
            j = i + 1
            while j < n and at(j) != c:
                j += 2 if at(j) == "\\" else 1
            if j < n and depth == 0:
                header += '""'
            i = j + 1
        elif c.isspace():
            if depth == 0:
                header += " "
            i += 1
        elif depth == 0:
            if c == ";":
                if re.match(r"\s*(typedef\b|((_Noreturn|inline)\s+)*static\b)", header):
                    headers.append((start if start is not None else line, " ".join(header.split()) + ";"))
                header, start = "", None
            elif c == "{":
                headers.append((start if start is not None else line, " ".join(header.split())))
                depth, header, start = 1, "", None
            else:
                header += c
                start = start if start is not None else line
            i += 1
        elif c == "{":
            depth += 1
            i += 1
        elif c == "}":
            depth, header, start = depth - 1, "", None
            i += 1
        else:
            i += 1
    return headers


def header_kind(h):
    if re.search(r";$", h):
        if re.match(r"typedef\b", h):
            return "type"
        if re.search(r"=|^[^(]*\(\s*\*", h):
            return "data"
        return "prototype" if "(" in h else "data"
    if re.match(r"typedef\b", h):
        return "type"
    if "=" in h:
        return "data"
    if "(" in h:
        return "function"
    if re.match(r"((static|const|extern)\s+)*(struct|union|enum)\b", h):
        return "type"
    return "other"


def text_problems(file, text):
    headers = top_level_headers(text)
    first_function = next((line for line, h in headers if header_kind(h) == "function"), None)
    problems = []
    for line, h in headers:
        kind = header_kind(h)
        if kind == "prototype":
            problems.append("vm/%s:%d: prototype of a static function (define it before its first use): %s"
                            % (file, line, h))
        elif first_function is not None and line > first_function and kind == "type":
            problems.append("vm/%s:%d: type definition after the first function (line %d): %s"
                            % (file, line, first_function, h))
    return problems


def test_scanner_finds_functions_and_late_type_definitions():
    headers = top_level_headers(
        "#define M(x) /* {\n  } */ \\\n  { x }\n"
        "static int helper(int a);\n"
        "static void (*hook)(int);\n"
        "static int count, table[2];\n"
        "typedef struct { int a; } t;\n"
        "static const char *s = \"{\";\n"
        "struct p *f(struct p *q);\n"
        "static int g(void) {\n  struct p *x = 0;\n  return '}';\n}\n"
        "static const int k[] = {1};\n"
        "static struct p *h(void) { return 0; }\n"
        "struct late {\n  int b;\n};\n"
        "typedef struct late late_t;\n"
        "  #define B {\n")
    # The last line is an indented directive: its brace opens nothing.
    assert [line for line, _ in headers] == [4, 5, 6, 7, 8, 10, 14, 15, 16, 19]
    assert [header_kind(h) for _, h in headers] == [
        "prototype", "data", "data", "type", "data", "function", "data", "function", "type", "type"
    ]

def test_late_types_and_static_prototypes_are_reported_with_their_lines():
    problems = text_problems(
        "x.c",
        "_Noreturn static void stop(void);\n"
        "int f(void) {\n  return 0;\n}\n"
        "struct x {\n  int a;\n};\n"
        "inline static int g(void);\n"
        "static int f2(void);\n")
    assert [re.match(r"vm/x[.]c:(\d+):", p).group(1) for p in problems] == ["1", "5", "8", "9"]

def test_no_late_type_definition_or_static_prototype_in_vm_c_files():
    files = vm_files()
    assert "interp.c" in files
    problems = [p for f in files for p in text_problems(f, (VM_DIR / f).read_text(encoding="utf-8"))]
    assert problems == [], "\n".join(problems)

def test_header_comment_bounds():
    def body(n):
        return "\n".join(" * line %d" % i for i in range(n))

    def source(n):
        return "/*\n" + body(n) + "\n */\nint x;\n"

    assert header_problems("a.c", source(3)) == []
    assert header_problems("a.c", source(8)) == []
    assert len(header_problems("a.c", source(2))) == 1
    assert len(header_problems("a.c", source(9))) == 1
    assert header_problems("tests/a_test.c", source(1)) == []
    assert header_problems("tests/a_test.c", source(4)) == []
    assert len(header_problems("tests/a_test.c", source(5))) == 1
    assert header_problems("a.c", "/* Copyright 2026 */\n" + source(3)) == []
    assert re.search(r"\Avm/a[.]c: no header comment", header_problems("a.c", "int x;\n/* late */\n")[0])
    assert re.search(r"\Avm/a[.]c: no header", header_problems("a.c", "// line\nint x;\n")[0])
    assert header_problems(
        "a.c", "/*\n * The license check of the TLS adapter.\n * Two.\n * Three.\n */\nint x;\n"
    ) == []
    assert len(header_problems("a.c", "/* Copyright 2026 */\nint x;\n/* late */\n")) == 1
    assert len(header_problems("a.c", "/* Copyright 2026 */\n/* one line */\nint x;\n")) == 1
    assert header_problems("a.c", "/*\n * one\n *\n * two\n *\n * three\n */\nint x;\n") == []
    assert len(header_problems("a.c", "/*\n * one\n *\n *\n * two\n */\nint x;\n")) == 1

def test_every_vm_c_file_starts_with_a_header_comment_of_the_right_length():
    files = header_files()
    assert "interp.c" in files
    assert "port.h" in files
    assert "tests/map_test.c" in files
    problems = [p for f in files for p in header_problems(f, (VM_DIR / f).read_text(encoding="utf-8"))]
    assert problems == [], "\n".join(problems)


# A union type of vm/ (typedef union { ... } name;): the members are flat, so the first "}" closes it.
UNION_TYPEDEF = re.compile(r"typedef\s+union\s*\w*\s*\{[^}]*\}\s*(\w+)\s*;")


def union_brace_problems(texts):
    """`name x = {...}` for a union type of TEXTS (file -> source). C11 sets only the first member of a union from a
    brace initializer, so the other bytes are unset: a union is zeroed with memset (vm/ffi.c)."""
    names = {m.group(1) for text in texts.values() for m in UNION_TYPEDEF.finditer(text)}
    if not names:
        return []
    initialized = re.compile(r"\b(%s)\s+\w+(\s*\[[^]]*\])?\s*=\s*\{" % "|".join(sorted(names)))
    return ["vm/%s:%d: %s zeroed with a brace initializer: only its first member is set; use memset"
            % (f, n, m.group(1))
            for f, text in texts.items()
            for n, line in enumerate(text.splitlines(), 1)
            for m in [initialized.search(line)] if m]


def test_no_union_is_zeroed_with_a_brace_initializer():
    assert union_brace_problems({"u.h": "typedef union {\n  int i;\n  long l;\n} word;\n",
                                 "u.c": "word a;\nword b = {0};\nword c[2] = {{0}};\n"}) == [
        "vm/u.c:2: word zeroed with a brace initializer: only its first member is set; use memset",
        "vm/u.c:3: word zeroed with a brace initializer: only its first member is set; use memset"]
    texts = {f: (VM_DIR / f).read_text(encoding="utf-8") for f in header_files()}
    assert "ffi_os.h" in texts
    problems = union_brace_problems(texts)
    assert problems == [], "\n".join(problems)


# Every abort of the vendored bdwgc (both checkouts: master for Linux and macOS, release-8_2 for Windows) whose text
# speaks of memory, space or allocation, reviewed: True when it means the system refused memory, which on_gc_abort
# (vm/value.c) ends with the out-of-memory line, False for a fault, which stays "internal GC error". An update of
# bdwgc that adds or rewords one fails here until this table is reviewed.
# The regex sees only a literal first argument, not the aborts built by ABORT_ON_REMAP_FAIL (os_dep.c), "... failed".
# Reviewed outside the regex, and internal: "Too many retries to collect/expand" (alloc.c), which GC_set_max_retries at
# 2 or below in vm/value.c never reaches.
GC_MEMORY_ABORTS = {
    "Failed to allocate free list for new kind": True,
    "Failed to allocate freelist for new kind": True,
    "Failed to allocate memory for the initial thread": True,
    "Failed to allocate memory for thread registering": True,
    "Insufficient memory for address map": True,
    "Insufficient memory for back edges": True,
    "Insufficient memory for heap sections": True,
    "Insufficient memory for main local_mark_stack": True,
    "Insufficient space for /proc pagemap buffer": True,
    "Insufficient space for /proc read": True,
    "Insufficient space for /proc/self/maps buffer": True,
    "Insufficient space for initial table allocation": True,
    "Not enough memory to process remapping": True,
    "Bad VirtualAlloc result": False,
    "Cannot allocate executable pages": False,
    "Deallocating excessively large block.  Too large an allocation?": False,
    "Duplicate large block deallocation": False,
    "Failed to create key for local allocator": False,
    "Failed to set thread specific allocation pointers": False,
    "GC_init_gcj_malloc: bad index": False,
    "GC_init_gcj_malloc_mp: bad index": False,
    "GC_init_gcj_malloc_mp: bad offset": False,
    "Invalid pointer passed to realloc()": False,
    "MAKE_BACK_GRAPH: Out of in-progress space: ": False,
    "GC_unix_get_mem: Memory returned by mmap is not aligned to HBLKSIZE.": False,
    "Memory returned by mmap is not aligned to HBLKSIZE": False,
    "Needed too much space for back edges:": False,
    "Needed too much space for back edges: adjust ": False,
    "Redirected malloc() called during GC init": False,
    "Too many GC-allocated memory sections: Increase MAX_HEAP_SECTS": False,
    "VirtualAlloc remapping failed": False,
    "mach_port_allocate failed (exception port)": False,
    "mach_port_allocate failed (reply port)": False,
    # release-8_2 only, and only on E2K, which the VM does not run on.
    "Could not allocate memory for procedure stack": False,
    "Could not map memory for procedure stack": False,
    "munmap failed (for procedure stack space)": False,
}
GC_MEMORY_WORDS = re.compile(r"memory|space|alloc", re.I)


def c_strings(text):
    return re.findall(r'"((?:[^"\\]|\\.)*)"', text)


def test_every_memory_abort_of_the_vendored_bdwgc_is_reviewed_and_mapped_as_reviewed():
    # A worktree without the submodule has no bdwgc sources: a skip there (the pre-commit hook runs this), a failure in
    # CI, which checks the submodules out.
    sources = []
    for name in ("bdwgc", "bdwgc-windows"):
        found = sorted((VM_DIR / "third_party" / name).glob("*.c"))
        require(found, f"vm/third_party/{name} is not checked out: git submodule update --init vm/third_party/{name}")
        sources += found
    aborts = set()
    for source in sources:
        text = source.read_text(encoding="utf-8", errors="replace")
        aborts.update(re.findall(r'\bABORT(?:_ARG\d)?\(\s*"((?:[^"\\]|\\.)*)"', text))
    assert {message for message in aborts if GC_MEMORY_WORDS.search(message)} == set(GC_MEMORY_ABORTS)

    value = (VM_DIR / "value.c").read_text(encoding="utf-8")
    prefixes = tuple(c_strings(re.search(r"prefixes\[\] = \{(.*?)\};", value, re.S).group(1)))
    assert {message: message.startswith(prefixes) for message in GC_MEMORY_ABORTS} == GC_MEMORY_ABORTS
    assert all(any(message.startswith(prefix) for message in GC_MEMORY_ABORTS) for prefix in prefixes), prefixes

    # vm/tests/gc_thread_test.c sends one message of each prefix and expects the out-of-memory line.
    test = (VM_DIR / "tests" / "gc_thread_test.c").read_text(encoding="utf-8")
    sent = c_strings(re.search(r"out_of_memory\[\] = \{(.*?)\};", test, re.S).group(1))
    assert all(GC_MEMORY_ABORTS.get(message) for message in sent), sent
    assert all(any(message.startswith(prefix) for message in sent) for prefix in prefixes), sent
