#!/usr/bin/env python3
"""The `changes` job of ci.yml: which parts of CI a pull request needs, from the files it changes.

    git diff --name-only HEAD^1 HEAD | ci_changes.py     classify the changed files (one per line on stdin)
    ci_changes.py --all                                  everything runs (a push, a manual run, a failed diff)

It prints the lines a step appends to $GITHUB_OUTPUT:

    c             the C half (sanitizers, TSan, lint, layers, JIT on arm64)
    trace         make vm-trace-off
    cchecker      the cchecker job
    shared        the shared-state locks job (make test-shared): C, or a module, helper or fixture of VM_PY_TESTS changed
    platforms     platforms.yml: all five systems
    std_only      the light path: only portable std/ modules, their tests and docs changed
    std_tests     on the light path, the test modules of the changed std modules
    std_fixtures  on the light path, the VM goldens that import them

A std module is portable when the front end does not compile it in: not the files that `compiler/` (with
`compiler/embedded/`) imports, transitively, and not FRONT_END_STD.
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The VM, the front end or tools/release.py also know std/logger, std/actor and std/eag by name.
FRONT_END_STD = ("MODULES", "CORE", "agentica.toml", "prelude/", "test/", "bdd/", "bdd.agc", "analysis.agc",
                 "logger.agc", "actor.agc", "eag.agc")
DOCS = ("docs/", "site/content/", "site/content.es/")
# tests/test_skill_catalog.py checks the builtin names this skill writes.
PROGRAMMING_SKILL = ".agents/skills/agentica-programming/"
# The modules that check every std module or its page; every light path runs them.
ALWAYS = (
    "tests/test_error_kinds.py", "tests/test_frontend_catalog.py", "tests/test_frontend_modules.py",
    "tests/test_single_binary.py", "tests/test_site_examples.py", "tests/test_stdlib_docs.py",
    "tests/test_stdlib_modules.py", "tests/test_style_line_width.py", "tests/test_unit_test.py",
)
C_PATHS = re.compile(
    r"vm/|tests/fixtures/native/|examples/ffi/[^/]*\.c$|Makefile$|mk/|\.gitmodules$|\.clang-tidy$"
    r"|\.github/workflows/ci\.yml$|\.github/actions/"
)
# `make test-shared` runs VM_PY_TESTS of mk/vm-test.mk (tests/test_ci_tools.py keeps this list in step with it): C, those
# modules and their helpers, and the fixtures they read. Not stdlib/ or compiler/: only C breaks a lock.
SHARED_PATHS = re.compile(
    C_PATHS.pattern
    + r"|tests/(test_vm_diff_[0-9]+|test_vm_(heap_limit|stop|signals|stdout|file_lines|os|tcp|dns|tls|http|websocket"
    r"|http_proxy|test_protocol|child_channel|child_channel_posix|channel|trace|multicore|native|native_module|jit)"
    r"|test_single_binary|test_std_analysis|vm_diff_support|agentica_test|conftest)\.py$"
    r"|tests/fixtures/(vm|tls|native|rsa|single-binary|analysis)/"
    r"|tests/fixtures/(channel-close-peer|channel-peer|channel-run|child-channel|child_channel|dns_shim|http-peer"
    r"|http-proxy-peer|http-server-peer|http-stream-peer|lines-peer|multicore-child|stdout-peer|stop-peer|tcp-peer"
    r"|test-protocol-peer|tls-peer|websocket_client)[^/]*$"
)
CCHECKER_PATHS = re.compile(
    r"vm/|Makefile$|mk/|\.gitmodules$|\.clang-tidy$|cchecker\.toml$|cchecker-baseline\.json$"
    r"|\.github/workflows/ci\.yml$|\.github/actions/"
)
PLATFORM_PATHS = re.compile(
    r"vm/|tests/fixtures/native/|examples/ffi/|examples/native_module/|Makefile$|mk/|\.gitmodules$"
    r"|bootstrap/stage0\.agcb$|VERSION$|tools/release\.py$|tools/release-check\.sh$|\.github/workflows/release\.yml$"
    r"|\.github/workflows/platforms\.yml$|\.github/actions/|tools/ci_systems\.py$|tools/conformance\.py$"
    r"|tests/(agentica_test|conftest)\.py$|tests/(test_)?windows_[^/]*\.py$|tests/test_process[^/]*\.py$"
    r"|tests/test_filesystem\.py$|tests/[^/]*_posix\.py$|tests/[^/]*_support\.py$|tests/fixtures/.*\.c$"
    r"|\.gitattributes$|tools/ci_changes\.py$|compiler/io/native_build\.agc$"
    r"|compiler/packages/native_(library|build)\.agc$|pyproject\.toml$|poetry\.lock$"
)
TRACE_PATHS = re.compile(r"vm/trace\.|vm/tests/trace_test\.c$")
# tests/std/ runs through tests/test_unit_test.py; the frozen manifests read their own copy of stdlib/.
SELF_TESTED = {("tests", "std")}
FROZEN = ("tests", "fixtures", "frontend", "frozen")
# A module that many tests use (std/queue is the std module of the front-end tests) takes the full path.
MAX_TESTS = 15
IMPORT = re.compile(r'^import\b.*\bfrom\s+"std/([\w/]+)"', re.M)


class FullPath(Exception):
    pass


def read(path):
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def tracked(root, *folders):
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", *folders],
                            check=True, capture_output=True).stdout
    return [Path(name) for name in listed.decode("utf-8").split("\0") if name]


def std_modules(root):
    """Every std module by name (`queue`, `bdd/tags`) and the std modules it imports."""
    return {
        str(rel.relative_to("stdlib").with_suffix("")): set(IMPORT.findall(read(root / rel)))
        for rel in tracked(root, "stdlib")
        if rel.suffix == ".agc"
    }


def front_end_std(root, modules):
    """The std modules that the binary's front end carries compiled in."""
    sources = [root / rel for rel in tracked(root, "compiler") if rel.suffix == ".agc"]
    todo = [name for path in sources for name in IMPORT.findall(read(path))]
    todo += [name for name in modules if (name + ".agc").startswith(FRONT_END_STD)]
    seen = set()
    while todo:
        name = todo.pop()
        if name not in seen:
            seen.add(name)
            todo.extend(modules.get(name, ()))
    return seen


def dependents(changed, modules):
    """The changed modules and every module that imports one of them, transitively."""
    found = set(changed)
    grew = True
    while grew:
        grew = False
        for name, imports in modules.items():
            if name not in found and imports & found:
                found.add(name)
                grew = True
    return found


def module_of(path, portable):
    """The portable std module a changed file belongs to, or None."""
    parts = path.split("/")
    if path.startswith("stdlib/") and path.endswith(".agc"):
        name = path.removeprefix("stdlib/").removesuffix(".agc")
    elif len(parts) == 3 and path.startswith("tests/std/") and path.endswith("_test.agc"):
        name = parts[2].removesuffix("_test.agc")
    elif len(parts) == 2 and re.fullmatch(r"tests/test_std_\w+\.py", path):
        name = parts[1].removeprefix("test_std_").removesuffix(".py")
    elif len(parts) > 3 and path.startswith("tests/fixtures/"):
        name = parts[2]
    else:
        return None
    return name if name in portable else None


def users(name, root):
    """The test modules and VM goldens that cover the uses of std/<name>; FullPath when a use maps to none."""
    uses = re.compile(r"std/" + re.escape(name) + r"(?![\w/])")
    py = sorted((root / "tests").glob("test_*.py"))
    tests, fixtures = set(), set()
    for rel in tracked(root, "tests", "examples", "site/content"):
        path = root / rel
        if rel.parts[:2] in SELF_TESTED or rel.parts[:4] == FROZEN:
            continue
        if not uses.search(read(path)):
            continue
        if rel.parts[0] == "examples":
            tests.add("tests/test_examples.py")
        elif rel.parts[0] == "site":
            tests.add("tests/test_site_examples.py")
        elif len(rel.parts) == 2 and path.name.startswith("test_") and path.suffix == ".py":
            tests.add(str(rel))
        elif rel.parts[:3] == ("tests", "fixtures", "vm"):
            fixture = path.name.split(".")[0]
            if len(rel.parts) != 4 or not (path.parent / f"{fixture}.agc").is_file():
                raise FullPath(f"{rel} uses std/{name} and is no VM golden")
            fixtures.add(fixture)
        elif rel.parts[:3] == ("tests", "fixtures", "frontend"):
            owner = root / "tests" / f"test_frontend_{rel.parts[3]}.py"
            if not owner.is_file():
                raise FullPath(f"{rel} uses std/{name} and has no test module")
            tests.add(str(owner.relative_to(root)))
        else:
            key = Path(rel.parts[2] if rel.parts[1] == "fixtures" else rel.parts[1]).stem
            named = re.compile(r"[\"'/]" + re.escape(key) + r"(\.\w+)?[\"'/]")
            owners = [str(p.relative_to(root)) for p in py if p != path and named.search(read(p))]
            if not owners:
                raise FullPath(f"{rel} uses std/{name} and no test module names {key}")
            tests.update(owners)
    return tests, fixtures


def is_docs(path):
    return path.startswith(DOCS) or path.endswith(".md") and (path.startswith(".agents/") or "/" not in path)


def light_path(files, root):
    """(std_tests, std_fixtures) when every file is a portable std module, its tests or docs; else FullPath."""
    modules = std_modules(root)
    portable = set(modules) - front_end_std(root, modules)
    changed = set()
    for path in files:
        if is_docs(path) or path == "tests/test_unit_test.py":
            continue
        name = module_of(path, portable)
        if name is None:
            raise FullPath(f"{path} is not a portable std module, its tests or docs")
        changed.add(name)
    if not changed:
        raise FullPath("no portable std module changed")
    tests, fixtures = set(), set()
    for name in dependents(changed, modules):
        own = root / "tests" / f"test_std_{name}.py"
        if own.is_file():
            tests.add(str(own.relative_to(root)))
        found = users(name, root)
        tests |= found[0]
        fixtures |= found[1]
    tests -= set(ALWAYS)
    if len(tests) > MAX_TESTS:
        raise FullPath(f"{len(tests)} test modules use the changed std modules (more than {MAX_TESTS})")
    if any(path.startswith(PROGRAMMING_SKILL) for path in files):
        tests.add("tests/test_skill_catalog.py")
    return sorted(tests | set(ALWAYS)), sorted(fixtures)


def classify(files, root=ROOT):
    files = [f for f in files if f]
    try:
        light = light_path(files, root)
    except FullPath as reason:
        print(f"full path: {reason}", file=sys.stderr)
        light = None
    platform = next((f for f in files if PLATFORM_PATHS.match(f)), None)
    print(f"platforms: all five ({platform})" if platform else "platforms: none (no file needs them)", file=sys.stderr)
    return {
        "c": any(C_PATHS.match(f) for f in files),
        "trace": any(TRACE_PATHS.match(f) for f in files),
        "cchecker": any(CCHECKER_PATHS.match(f) for f in files),
        "shared": any(SHARED_PATHS.match(f) for f in files),
        "platforms": platform is not None,
        "std_only": light is not None,
        "std_tests": " ".join(light[0]) if light else "",
        "std_fixtures": " ".join(light[1]) if light else "",
    }


def everything():
    return {"c": True, "trace": True, "cchecker": True, "shared": True, "platforms": True, "std_only": False, "std_tests": "",
            "std_fixtures": ""}


def main(argv):
    out = everything() if argv[1:] == ["--all"] else classify(sys.stdin.read().splitlines())
    for key, value in out.items():
        print(f"{key}={str(value).lower() if isinstance(value, bool) else value}")


if __name__ == "__main__":
    main(sys.argv)
