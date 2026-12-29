"""The tools of the site, without Hugo: tools/site_translations.py and tools/nix_hashes.py.

For the translations (the structure rules of the Spanish pages, the stale marker and its built cross-check), fixture
trees hold one English page and its Spanish copy; the tool runs on them through its CLI (`main`). For the Nix flake's
hashes, the choice of releases runs on SHA256SUMS texts, and the CLI on a tagged git repository and a local server.
"""
import base64
import hashlib
import importlib.util
import json
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import pytest

from tests.agentica_test import ROOT

ENGLISH = """---
title: Lists
description: A page for the tests.
weight: 2
---

# Lists

Intro paragraph.

## Reading lists

A list of items:

- one
- two

| a | b |
| - | - |
| 1 | 2 |

```agentica
let x = 1
```

{{< example title="Count words" >}}

```agentica
let x = 1
```

{{< /example >}}

See [the tour](/tour/) and `x`.

Double backticks: ``a`b``.
"""

SPANISH = """---
title: Listas
description: Una página para las pruebas.
weight: 2
source_hash: "{hash}"
---

# Listas {#lists}

Párrafo de introducción.

## Lectura de listas {#reading-lists}

Una lista de elementos:

- uno
- dos

| a | b |
| - | - |
| 1 | 2 |

```agentica
let x = 1
```

{{< example title="Contar palabras" >}}

```agentica
let x = 1
```

{{< /example >}}

Mira [el tour](/tour/) y `x`.

Comillas dobles: ``a`b``.
"""


def load_tool(name="site_translations"):
    spec = importlib.util.spec_from_file_location("agentica_" + name, ROOT / "tools" / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


tool = load_tool()
nix = load_tool("nix_hashes")


def write_pages(root, english=ENGLISH, spanish=SPANISH):
    """The English page and its Spanish copy, with the hash of the English file as the Spanish source_hash."""
    en = root / "site" / "content" / "lists.md"
    es = root / "site" / "content.es" / "lists.md"
    en.parent.mkdir(parents=True, exist_ok=True)
    es.parent.mkdir(parents=True, exist_ok=True)
    en.write_text(english, encoding="utf-8")
    es.write_text(spanish.replace("{hash}", hashlib.sha256(english.encode()).hexdigest()[:12]), encoding="utf-8")
    return en, es


def run(capsys, root, *args):
    code = tool.main(["--root", str(root), *args])
    return code, capsys.readouterr().out


def codes(out, level="error"):
    return {line.split()[1] for line in out.splitlines() if line.startswith(level + " ")}


def newer(english=ENGLISH):
    """The English page after an edit that keeps its paragraphs: a new sentence in the first one."""
    return english.replace("Intro paragraph.", "Intro paragraph. A new sentence.")


def test_a_translation_with_the_same_structure_passes(tmp_path, capsys):
    write_pages(tmp_path)
    assert run(capsys, tmp_path, "check") == (0, "1 Spanish pages, 0 errors\n")


@pytest.mark.parametrize("rule, edit", [
    ("front-matter", lambda s: s.replace("title: Listas\n", "")),
    ("front-matter", lambda s: s.replace("weight: 2", "weight: 3")),
    ("front-matter", lambda s: s.replace("weight: 2", "weight: 2\ndraft: false")),
    ("front-matter", lambda s: s.replace("source_hash:", "source_stamp:")),
    ("front-matter", lambda s: s.replace('source_hash: "{hash}"', "source_hash: {hash}")),
    ("front-matter", lambda s: s.replace('source_hash: "{hash}"', 'source_hash: "AB{hash}"')),
    ("front-matter", lambda s: s.replace('source_hash: "{hash}"', 'source_hash: "{hash}"x')),
    ("code", lambda s: s.replace("let x = 1", "let x = 2")),
    ("code", lambda s: s.replace("```agentica\nlet x = 1\n```\n\n{{< /example",
                                 "```text\nlet x = 1\n```\n\n{{< /example")),
    ("heading", lambda s: s.replace("## Lectura de listas {#reading-lists}", "### Lectura de listas {#reading-lists}")),
    ("heading", lambda s: s.replace(" {#reading-lists}", "")),
    ("heading", lambda s: s.replace("{#reading-lists}", "{#lectura}")),
    ("span", lambda s: s.replace("`x`", "`y`")),
    ("span", lambda s: s.replace("``a`b``", "``a`c``")),
    ("span", lambda s: s.replace("Una página para las pruebas.", "Una página para las `pruebas`.")),
    ("links", lambda s: s.replace("(/tour/)", "(/library/)")),
    ("links", lambda s: s.replace("{{< example", "{{< examples")),
    ("links", lambda s: s.replace('{{< example title="Contar palabras" >}}',
                                  '{{< example title="Contar palabras" open >}}')),
    ("shape", lambda s: s.replace("- dos\n", "")),
    ("shape", lambda s: s.replace("| 1 | 2 |\n", "| 1 | 2 |\n| 3 | 4 |\n")),
    ("shape", lambda s: s.replace("Párrafo de introducción.", "Párrafo de\n\nintroducción.")),
])
def test_a_broken_rule_is_an_error_with_its_code(tmp_path, capsys, rule, edit):
    write_pages(tmp_path, spanish=edit(SPANISH))
    code, out = run(capsys, tmp_path, "check")
    assert code == 1 and codes(out) == {rule}, out


@pytest.mark.parametrize("english_edit, spanish_edit", [
    (lambda s: s.replace("weight: 2", "weight: 2\nurl: /lists/"), lambda s: s),
    (lambda s: s, lambda s: s.replace("weight: 2", "weight: 2\naliases: [/old/]")),
])
def test_a_copied_key_must_be_on_both_pages(tmp_path, capsys, english_edit, spanish_edit):
    write_pages(tmp_path, english=english_edit(ENGLISH), spanish=spanish_edit(SPANISH))
    code, out = run(capsys, tmp_path, "check")
    assert code == 1 and codes(out) == {"front-matter"}, out


def test_a_longer_fence_and_a_tilde_fence_are_code(tmp_path, capsys):
    front = "---\ntitle: T\ndescription: D\n{source}---\n\n"
    body = "~~~agentica\n`a`\n~~~\n\n````text\n```\n`b`\n````\n\nSee `c`.\n"
    # A span inside a ~~~ block is code, so only the code rule fails. A span after a ```` block is prose.
    for replaced, rule in (("`a`", "code"), ("`c`", "span")):
        spanish = front.format(source='source_hash: "{hash}"\n') + body.replace(replaced, "`z`")
        write_pages(tmp_path, english=front.format(source="") + body, spanish=spanish)
        code, out = run(capsys, tmp_path, "check")
        assert code == 1 and codes(out) == {rule}, out


def test_a_page_with_no_english_page_is_an_orphan(tmp_path, capsys):
    write_pages(tmp_path)
    (tmp_path / "site" / "content" / "lists.md").unlink()
    code, out = run(capsys, tmp_path, "check")
    assert code == 1 and codes(out) == {"orphan"}, out


def test_status_lists_a_page_with_no_english_page(tmp_path, capsys):
    write_pages(tmp_path)
    (tmp_path / "site" / "content" / "lists.md").unlink()
    code, out = run(capsys, tmp_path, "status")
    assert code == 0 and out.splitlines() == ["English pages: 0; Spanish pages: 1; stale: 0", "orphan lists.md"], out


def test_a_stale_page_warns_and_strict_fails(tmp_path, capsys):
    en, _ = write_pages(tmp_path)
    en.write_text(newer(), encoding="utf-8")
    code, out = run(capsys, tmp_path, "check")
    assert code == 0 and codes(out, "warning") == {"stale"}, out
    code, out = run(capsys, tmp_path, "check", "--strict")
    assert code == 1 and codes(out) == {"stale"}, out
    assert run(capsys, tmp_path, "status")[1].splitlines()[0] == "English pages: 1; Spanish pages: 1; stale: 1"


def test_a_stale_page_skips_the_structure_checks_and_a_fresh_one_does_not(tmp_path, capsys):
    broken = SPANISH.replace("`x`", "`y`").replace("- dos\n", "")
    en, es = write_pages(tmp_path, spanish=broken)
    code, out = run(capsys, tmp_path, "check")
    assert code == 1 and codes(out) == {"span", "shape"}, out
    en.write_text(newer(), encoding="utf-8")
    code, out = run(capsys, tmp_path, "check")
    assert code == 0 and codes(out, "warning") == {"stale"} and codes(out) == set(), out
    code, out = run(capsys, tmp_path, "check", "--strict")
    assert code == 1 and codes(out) == {"stale"}, out


def test_a_stale_page_still_checks_its_front_matter(tmp_path, capsys):
    en, _ = write_pages(tmp_path, spanish=SPANISH.replace("weight: 2", "weight: 2\ndraft: false"))
    en.write_text(newer(), encoding="utf-8")
    code, out = run(capsys, tmp_path, "check")
    assert code == 1 and codes(out) == {"front-matter"}, out


@pytest.mark.parametrize("digest", ["123456789012", "12e4567890ab"])
def test_stamp_writes_a_quoted_hash_that_is_read_back_as_a_string(tmp_path, capsys, monkeypatch, digest):
    en, es = write_pages(tmp_path, spanish=SPANISH.replace('source_hash: "{hash}"\n', ""))
    monkeypatch.setattr(tool, "digest", lambda path: digest)
    assert tool.main(["--root", str(tmp_path), "stamp", str(es)]) == 0
    capsys.readouterr()
    assert f'source_hash: "{digest}"\n---' in es.read_text(encoding="utf-8")
    assert run(capsys, tmp_path, "check") == (0, "1 Spanish pages, 0 errors\n")


def test_stamp_writes_the_hash_of_the_english_bytes_and_the_check_is_clean(tmp_path, capsys):
    en, es = write_pages(tmp_path, spanish=SPANISH.replace('source_hash: "{hash}"\n', ""))
    en.write_text(newer(), encoding="utf-8")
    assert tool.main(["--root", str(tmp_path), "stamp", str(es)]) == 0
    capsys.readouterr()
    stamped = es.read_text(encoding="utf-8")
    assert f'source_hash: "{hashlib.sha256(en.read_bytes()).hexdigest()[:12]}"\n---' in stamped
    assert run(capsys, tmp_path, "check") == (0, "1 Spanish pages, 0 errors\n")


def built_page(root, marked):
    page = root / "built" / "es" / "lists" / "index.html"
    page.parent.mkdir(parents=True, exist_ok=True)
    page.write_text("<body>" + ("<aside data-translation=stale>" if marked else "") + "</body>", encoding="utf-8")
    return root / "built"


def test_the_built_site_marks_exactly_the_stale_pages(tmp_path, capsys):
    en, _ = write_pages(tmp_path)
    en.write_text(newer(), encoding="utf-8")
    built = built_page(tmp_path, marked=True)
    assert run(capsys, tmp_path, "check", "--built", str(built))[0] == 0
    built_page(tmp_path, marked=False)
    code, out = run(capsys, tmp_path, "check", "--built", str(built))
    assert code == 1 and codes(out) == {"built"}, out


def test_a_fresh_page_must_not_be_marked_stale_in_the_build(tmp_path, capsys):
    write_pages(tmp_path)
    built = built_page(tmp_path, marked=True)
    code, out = run(capsys, tmp_path, "check", "--built", str(built))
    assert code == 1 and codes(out) == {"built"}, out


def test_a_page_missing_from_the_build_is_an_error(tmp_path, capsys):
    write_pages(tmp_path)
    code, out = run(capsys, tmp_path, "check", "--built", str(tmp_path / "empty"))
    assert code == 1 and codes(out) == {"built"} and "no built page" in out, out


def test_each_system_takes_the_newest_release_that_has_its_archive():
    def sums(version, *platforms, digest="ab" * 32):
        return "".join(f"{digest}  agentica-{version}-{p}.tar.gz\n" for p in platforms)

    releases = {
        "0.53.0": None,
        "0.52.0": sums("0.52.0", "linux-x86_64") + "abc123  agentica-0.52.0-macos-x86_64.tar.gz\n",
        "0.51.0": sums("0.51.0", "linux-x86_64", "macos-arm64", "macos-x86_64"),
    }
    old = [{"system": system, "platform": platform, "version": "0.50.0", "hash": "old"}
           for system, platform in (("x86_64-linux", "linux-x86_64"), ("aarch64-darwin", "macos-arm64"),
                                    ("x86_64-darwin", "macos-x86_64"), ("aarch64-linux", "linux-arm64"))]
    found = nix.choose(old, ["0.53.0", "0.52.0", "0.51.0", "0.49.0"], releases.__getitem__)
    assert {system: entry["version"] for system, entry in found.items()} == {
        "x86_64-linux": "0.52.0", "aarch64-darwin": "0.51.0", "x86_64-darwin": "0.51.0"}
    assert found["x86_64-linux"]["hash"] == "sha256-q6urq6urq6urq6urq6urq6urq6urq6urq6urq6urq6s="


class Sums(BaseHTTPRequestHandler):
    """The files of `server.files` by path; 403 for any other."""

    def do_GET(self):
        self.server.asked.append(self.path)
        body = self.server.files.get(self.path)
        if body is None:
            self.send_error(403)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def test_a_build_is_refreshed_marked_and_pruned(tmp_path, monkeypatch):
    checked_in = (ROOT / "site" / "data" / "nix.json").read_bytes()
    entries = json.loads(checked_in)
    versions = sorted({e["version"] for e in entries}, key=nix.version_key)
    root, site = tmp_path / "repo", tmp_path / "cache" / "lacking"
    data = root / "site" / "data" / "nix.json"
    data.parent.mkdir(parents=True)
    data.write_bytes(checked_in)
    site.mkdir(parents=True)
    (tmp_path / "cache" / "whole").mkdir()

    def git(*args):
        identity = ["-c", "user.name=t", "-c", "user.email=t@localhost", "-c", "commit.gpgsign=false",
                    "-c", "tag.gpgsign=false"]
        subprocess.run(["git", "-C", str(root), *identity, *args], check=True, capture_output=True)

    git("init", "-q")
    git("commit", "-q", "--allow-empty", "-m", "release")
    for tag in [*versions, "900.0.0-beta.1", "900.0.0", "901.0.0"]:
        git("tag", tag)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Sums)
    server.asked = []
    server.files = {
        f"/{version}/SHA256SUMS": "".join(
            f"{base64.b64decode(e['hash'].removeprefix('sha256-')).hex()}  agentica-{version}-{e['platform']}.tar.gz\n"
            for e in entries if e["version"] == version).encode()
        for version in versions
    }
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = "http://127.0.0.1:%d" % server.server_address[1]
    summary = tmp_path / "summary.md"
    monkeypatch.setenv("no_proxy", "127.0.0.1")
    monkeypatch.setenv("GITHUB_STEP_SUMMARY", str(summary))
    monkeypatch.delenv("GITHUB_OUTPUT", raising=False)

    def build(version):
        (root / "VERSION").write_text(version + "\n", encoding="utf-8")
        server.asked.clear()
        assert nix.main(["refresh", url, "--root", str(root)]) == 0
        (site / ".nix-stale").unlink(missing_ok=True)
        assert nix.main(["mark", str(site), "--root", str(root)]) == 0
        assert (site / ".nix-stale").is_file()  # the macOS arm64 archive is older than either release
        assert data.read_bytes() == checked_in

    try:
        build(versions[-1])
        assert server.asked == [f"/{v}/SHA256SUMS" for v in reversed(versions)]
        build("900.0.0")
        assert server.asked == ["/900.0.0/SHA256SUMS"]
    finally:
        server.shutdown()
        server.server_close()
    assert "900.0.0: cannot read SHA256SUMS: HTTP Error 403" in summary.read_text(encoding="utf-8")
    assert nix.main(["prune", str(tmp_path / "cache")]) == 0
    assert [entry.name for entry in (tmp_path / "cache").iterdir()] == ["whole"]
