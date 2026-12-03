"""`agentica doc DIR -o OUT` through the product CLI: a Markdown page for each module of a folder and an index. The
cases read the files it writes and follow their links; they assert exit codes and diagnostic codes, never message
text."""
import json
import re
from pathlib import Path

from tests.agentica_test import cli, run, vm_environment

ROOT = Path(__file__).resolve().parent.parent

SHAPES = """## Shapes and their areas.
##
## Second paragraph.

import Units from "units"

## A shape.
enum Shape
  ## A square with its side.
  Square(Units.Length)
  Dot
end

## The area of `shape`.
def area(shape: Shape) -> Units.Length
  return 0
end

private

def hidden() -> Int
  return 1
end
"""

UNITS = """## Units of measure.

## A length in metres.
type Length = Int
"""

SERVER = """import {Shape} from "../shapes"
import Http from "std/http"
import Db from "pkg/db/db"

## Serves the area of a shape.
def serve(shape: Shape, request: Http.Request, pool: Db.Pool) -> Int
  return 0
end
"""

# A type and a function whose headings take one anchor: the second one is numbered.
QUEUE = """## A queue.
struct Queue
  size: Int
end

## A new queue named `"Queue"`.
def queue(name: String = "Queue") -> Queue
  return Queue(size: 0)
end
"""

# A module block, a re-export and a doc whose headings take anchors before the items'.
TOOLS = """## Tools.
##
## # Box
##
## ```
## # not a heading
## ```

import Units from "units"

export Units.Length

## A box.
struct Box
  size: Int
end

## Counting.
module Counter
  ## A box to start from.
  def start() -> Box = Box(size: 0)
end
"""

LINK = re.compile(r"\]\((?:<([^>]+)>|([^)<]+))\)")


def doc(cwd, *words):
    return run(cli() + ["doc", *words], env=vm_environment(), cwd=cwd)


def project(tmp_path):
    (tmp_path / "README.md").write_text("# Shapes\n\nA project.\n", encoding="utf-8")
    (tmp_path / "shapes.agc").write_text(SHAPES, encoding="utf-8")
    (tmp_path / "units.agc").write_text(UNITS, encoding="utf-8")
    (tmp_path / "queue.agc").write_text(QUEUE, encoding="utf-8")
    (tmp_path / "web").mkdir()
    (tmp_path / "web" / "server.agc").write_text(SERVER, encoding="utf-8")
    (tmp_path / "shapes_test.agc").write_text("def test_one() -> Result[Void]\n  ok()\nend\n", encoding="utf-8")
    (tmp_path / "test").mkdir()
    (tmp_path / "test" / "helper.agc").write_text("def helper() -> Int\n  return 1\nend\n", encoding="utf-8")
    return tmp_path


def follow(out):
    """Follows every relative link of the pages under `out`: a file, an anchor a heading of its page, and a source
    link the line of the export. Answers how many it followed."""
    followed = 0
    for page in out.rglob("*.md"):
        for target in ("".join(pair) for pair in LINK.findall(page.read_text(encoding="utf-8"))):
            if target.startswith("https://"):
                continue
            path, _, anchor = target.partition("#")
            reached = (page.parent / path).resolve() if path else page
            assert reached.is_file(), (page, target)
            if reached.suffix == ".md" and anchor:
                assert anchor in anchors(reached), (page, target)
            elif reached.suffix == ".agc":
                line = int(anchor.removeprefix("L"))
                text = reached.read_text(encoding="utf-8").splitlines()[line - 1].strip()
                assert text.startswith(("def ", "enum ", "type ", "struct ", "module ", "export ")), (page, target)
            followed += 1
    return followed


def anchors(page):
    """The anchors GitHub gives the headings of a page, a taken one numbered `-1`, `-2` and so on."""
    found, taken, fenced = set(), {}, False
    for line in page.read_text(encoding="utf-8").splitlines():
        if line.startswith("```"):
            fenced = not fenced
        elif line.startswith("#") and not fenced:
            text = line.lstrip("#").strip().lower().replace(" ", "-")
            base = "".join(char for char in text if char.isalnum() or char in "-_")
            count = taken.get(base, 0)
            taken[base] = count + 1
            found.add(base if count == 0 else "%s-%d" % (base, count))
    return found


def test_a_folder_gives_a_page_for_each_module_and_an_index_whose_links_all_resolve(tmp_path):
    folder = project(tmp_path)
    result = doc(folder, ".", "-o", "site")
    assert result.code == 0, result.stderr
    out = folder / "site"
    # The tests (a *_test.agc file and the test/ folder) have no page.
    assert sorted(path.relative_to(out).as_posix() for path in out.rglob("*.md")) == [
        "index.md", "queue.md", "shapes.md", "units.md", "web/server.md",
    ]
    index = (out / "index.md").read_text(encoding="utf-8")
    assert index.startswith("# Shapes\n\nA project.\n")
    # Each module with the first paragraph of its doc.
    assert "- [shapes](shapes.md): Shapes and their areas.\n" in index
    assert "- [web/server](web/server.md)\n" in index

    shapes = (out / "shapes.md").read_text(encoding="utf-8")
    assert shapes.startswith("# Module `shapes`\n\nShapes and their areas.\n\nSecond paragraph.\n")
    assert "```agentica\narea(shape: Shape) -> Units.Length\n```" in shapes
    assert "hidden" not in shapes
    server = (out / "web" / "server.md").read_text(encoding="utf-8")
    # A std/ module links to its page on the site; a package name is not linked.
    assert "[`Http.Request`](https://www.agentica-lang.com/agentica/library/io-and-system/network/)" in server
    assert "Db.Pool`]" not in server

    followed = follow(out)
    assert "[`Units.Length`](units.md#length)" in shapes
    assert "[`Shape`](#shape)" in shapes
    assert "[`Shape`](../shapes.md#shape)" in server
    # The struct Queue and the function queue: the function's heading is the second `queue`, and the string "Queue"
    # of its default links nothing.
    queue = (out / "queue.md").read_text(encoding="utf-8")
    assert "See: [`Queue`](#queue)\n" in queue
    assert {"module-queue", "queue", "queue-1"} <= anchors(out / "queue.md")
    # The index (4), a source link for each export (6), Units.Length in Shape and in area, Shape in area and in serve,
    # Queue in queue.
    assert followed == 15


def test_doc_headings_module_blocks_re_exports_and_a_path_with_a_space(tmp_path):
    folder = tmp_path / "my lib"
    folder.mkdir()
    (folder / "units.agc").write_text(UNITS, encoding="utf-8")
    (folder / "tools.agc").write_text(TOOLS, encoding="utf-8")
    result = doc(tmp_path, "my lib", "-o", "site")
    assert result.code == 0, result.stderr
    tools = (tmp_path / "site" / "tools.md").read_text(encoding="utf-8")
    # The heading of the doc takes `box`: the struct is `box-1`, and the function of the block links to it.
    assert "See: [`Box`](#box-1)\n" in tools
    assert "### start\n" in tools
    assert "[Source](<../my lib/tools.agc#L11>)" in tools
    # The index (2), a source link for each export (4: Length, Box, Counter, start, and Length in units), Box in start.
    assert follow(tmp_path / "site") == 8


def test_without_o_the_pages_go_to_doc_and_a_second_run_writes_them_again(tmp_path):
    folder = project(tmp_path)
    assert doc(folder, ".").code == 0
    first = (folder / "doc" / "shapes.md").read_text(encoding="utf-8")
    # The pages under the output folder are not modules of the folder: a second run gives the same pages.
    assert doc(folder, ".").code == 0
    assert (folder / "doc" / "shapes.md").read_text(encoding="utf-8") == first
    assert not (folder / "doc" / "doc").exists()


def test_a_module_that_does_not_parse_is_the_answer_and_nothing_is_written(tmp_path):
    folder = project(tmp_path)
    (folder / "broken.agc").write_text("def broken(\n", encoding="utf-8")
    result = run(cli() + ["--json", "doc", ".", "-o", "out/pages"], env=vm_environment(), cwd=folder)
    assert result.code == 1
    problem = json.loads(result.stderr)
    assert problem["code"] == "LEX-UNCLOSED-DELIMITER"
    assert not (folder / "out").exists()


def test_json_in_front_answers_with_the_output_folder_and_the_page_count(tmp_path):
    folder = project(tmp_path)
    result = run(cli() + ["--json", "doc", ".", "-o", "site"], env=vm_environment(), cwd=folder)
    assert result.code == 0, result.stderr
    assert json.loads(result.stdout) == {"out": "site", "pages": 5}


def refused(cwd, *words):
    result = run(cli() + ["--json", "doc", *words], env=vm_environment(), cwd=cwd)
    assert result.code == 2, words
    assert json.loads(result.stderr)["code"] == "QUERY-USAGE", words


def test_usage_errors(tmp_path):
    folder = project(tmp_path)
    for words in ([".", "-o"], [".", "--json"], [".", "-x", "out"], [".", "-o", "out", "extra"]):
        assert doc(folder, *words).code == 2, words
    (folder / "file").write_text("", encoding="utf-8")
    refused(folder, ".", "-o", "file")
    # An output folder that holds modules of the folder would hide them: refused, and nothing is written.
    for out in (".", "web"):
        refused(folder, ".", "-o", out)
    assert not (folder / "index.md").exists() and not (folder / "web" / "server.md").exists()
    # A folder of tests only has nothing to document.
    (folder / "checks").mkdir()
    (folder / "checks" / "area_test.agc").write_text("def test_one() -> Result[Void]\n  ok()\nend\n", encoding="utf-8")
    refused(folder, "checks", "-o", "site")
    # A module index.agc at the top would have the page of the index.
    (folder / "index.agc").write_text("def start() -> Int\n  return 1\nend\n", encoding="utf-8")
    refused(folder, ".", "-o", "site")
    assert not (folder / "site").exists()


def test_every_public_std_module_has_a_site_page():
    text = (ROOT / "compiler" / "docs" / "doc_site.agc").read_text(encoding="utf-8")
    table = dict(re.findall(r'^  "(std/[a-z_]+)": "([a-z/-]+)",$', text, re.M))
    modules = (ROOT / "stdlib" / "MODULES").read_text(encoding="utf-8").split()
    public = {"std/" + name.removesuffix(".agc") for name in modules if "/" not in name}
    assert set(table) == public
    for page in table.values():
        assert (ROOT / "site" / "content" / "library" / (page + ".md")).is_file(), page
