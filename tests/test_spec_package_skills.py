"""Package skills through the CLI, with a local git remote."""
import json
import tomllib

from tests.package_support import command, no_git_path, plain
from tests.package_support import git, remotes, ws  # noqa: F401 - remotes requires the git fixture
from tests.test_spec_package_workspace import at, files_of, lay_out

REPO = "owner/demo"
SKILL = "skills/demo/SKILL.md"
GUIDE = "---\ndescription: A guide\n---\n# Hello\n"
FILES = {"a.agc": "def value() -> Int = 42\n", "skills/demo/x.agc": "# x\n", SKILL: GUIDE,
         "skills/demo/references/a.md": "More\x1b[31m\n", "skills/demo/run.sh": "ignored"}


def test_skills_follow_the_pin_but_do_not_change_the_hash(ws, remotes, tmp_path):
    commit = remotes.publish(REPO, FILES, tag="v1")
    ws.write_manifest({})
    added = plain(ws, remotes, "add", "db", remotes.url(REPO), "--tag", "v1")
    assert added.stdout == "added db@v1\n", added.stderr
    lock = tomllib.loads((ws.project / "agentica.lock").read_text())
    assert lock["package"][0]["hash"] == "sha256:69bc5470081b89f96144f0f51f9a424a4f9c08d47cb60ae33d2510ff48e4afe9"
    root = ws.deps / "db"
    assert (root / SKILL).read_text() == (ws.folder(remotes.url(REPO), commit) / SKILL).read_text() == GUIDE
    assert not (root / "skills/demo/run.sh").exists()
    offline = no_git_path(tmp_path)
    assert plain(ws, remotes, "skills", PATH=offline).stdout == "db@v1  db  A guide\n"
    assert plain(ws, remotes, "skills", "db").stdout == "db@v1\n" + GUIDE
    ref = "references/a.md"
    out = plain(ws, remotes, "skills", "db/demo", ref)
    assert "More" in out.stdout and "\x1b" not in out.stdout
    result = json.loads(command(ws, remotes, "skills", "db", ref)[0].stdout)
    assert (result["version"], result["command"]) == (1, "skills")
    package = result["packages"][0]
    assert package["selector"] == "db/demo" and package["text"] == FILES["skills/demo/" + ref]
    (root / SKILL).write_text("edited")
    (ws.project / "main.agc").write_text('import Db from "pkg/db/a"\n\ndef main() -> Void\n  puts(Db.value())\nend\n')
    assert plain(ws, remotes, "check", "main.agc", PATH=offline).code == 0
    assert plain(ws, remotes, "install", PATH=offline).code == 0
    assert (root / SKILL).read_text() == GUIDE
    (root / "skills/demo" / ref).unlink()
    assert plain(ws, remotes, "install", PATH=offline).code == 0
    assert (root / "skills/demo" / ref).read_text() == FILES["skills/demo/" + ref]
    extra = root / "skills/demo/extra.md"
    extra.write_text("extra")
    assert plain(ws, remotes, "install", PATH=offline).code == 0
    assert not extra.exists()
    note = root / "note.txt"
    note.write_text("keep")
    assert plain(ws, remotes, "install", PATH=offline).code == 0
    assert note.exists()
    listed = json.loads(plain(ws, remotes, "skills", "--json").stdout)
    assert listed["packages"][0]["skills"] == [{"selector": "db", "description": "A guide"}]
    root.rename(ws.project / "away")
    problem = command(ws, remotes, "skills")[1]
    assert problem["code"] == "CHECK-IMPORT-PACKAGE" and "agentica install" in problem["help"]


def test_path_skills_are_live_and_confined(ws, remotes):
    root = ws.project / "local"
    lay_out(root, {"a.agc": "# module\n", "agentica.toml": 'name = "db"\n'})
    (ws.project / "alias").symlink_to(root, target_is_directory=True)
    ws.write_manifest({"db": {"path": "alias"}})
    assert plain(ws, remotes, "update").code == 0
    fallback = plain(ws, remotes, "skills", "db").stdout
    assert "agentica doc " in fallback and "a.agc" in fallback
    lay_out(root, {SKILL: GUIDE, "skills/orm/SKILL.md": "# Tables\n", "skills/orm/x.agc": "# code\n"})
    (root / "skills/orm/.hidden.md").write_text("hidden")
    (root / "skills/orm/SKILL.md").write_bytes(b"# Tables\r\nA\rB")
    listed = plain(ws, remotes, "skills", "db").stdout
    assert "db/orm" in listed and "db/demo" in listed
    assert plain(ws, remotes, "skills", "db/orm").stdout == "db@path\n# Tables\nA\\u000DB"
    assert command(ws, remotes, "skills", "db", "SKILL.md")[0].code == 2
    for file in (".hidden.md", "../demo/SKILL.md", str(root / SKILL), "x.agc", "a\\b.md", "C:x.md"):
        assert command(ws, remotes, "skills", "db/orm", file)[0].code == 2

    (root / "skills/orm/link.md").symlink_to(root / SKILL)
    assert command(ws, remotes, "skills", "db/orm", "link.md")[1]["code"] == "PKG-SYMLINK"


def test_skills_of_members_and_subdirs(ws, remotes):
    files = {**files_of(remotes), "common/" + SKILL: GUIDE}
    repo = ws.project / "repo"
    lay_out(repo, files)
    assert at(repo / "sqlite", ws, remotes, "update")[0].code == 0
    assert at(repo / "sqlite", ws, remotes, "skills", "common")[0].stdout == "common@workspace\n" + GUIDE
    path = "owner/agentica-packages"
    remotes.publish(path, files, tag="common-1")
    ws.write_manifest({})
    for flag, name in [(("--subdir", "common"), "lib"), (("--workspace",), "all")]:
        result = plain(ws, remotes, "add", name, remotes.url(path), "--tag", "common-1", *flag)
        assert result.code == 0, result.stderr
        target = name if name == "lib" else "all/common"
        assert plain(ws, remotes, "skills", target).stdout == target + "@common-1\n" + GUIDE


def test_fetch_rejects_links_under_skills(ws, remotes):
    remotes.publish(REPO, {"a.agc": "# a\n"}, links={SKILL: "../../a.agc"}, tag="v1")
    ws.write_manifest({})
    assert command(ws, remotes, "add", "db", remotes.url(REPO), "--tag", "v1")[1]["code"] == "PKG-SYMLINK"


def test_uppercase_skills_is_an_ordinary_folder(ws, remotes):
    files = {"a.agc": "# a\n", "SKILLS/demo/SKILL.md": "x" * (1024 * 1024 + 1)}
    remotes.publish(REPO, files, links={"SKILLS/notes.md": "../a.agc"}, tag="v1")
    ws.write_manifest({})
    added = plain(ws, remotes, "add", "db", remotes.url(REPO), "--tag", "v1", "--group", "test")
    assert added.code == 0, added.stderr
    assert plain(ws, remotes, "skills").stdout == "db@v1  (no skill)\n"


def test_skill_descriptions(ws, remotes):
    cases = ['one\n  two', '\n  one\n  two', '>+\n  one\n\n  two', '|-\n  one\n  two',
             '"one\n  two"', "'one two'"]
    files = {f"skills/s{i}/SKILL.md": f"---\ndescription: {value}\nname: demo\n---\n"
             for i, value in enumerate(cases)}
    lay_out(ws.project / "local", {"agentica.toml": 'name = "db"\n', **files})
    ws.write_manifest({"db": {"path": "local"}})
    assert plain(ws, remotes, "update").code == 0
    assert plain(ws, remotes, "skills").stdout.splitlines() == [
        f"db@path  db/s{i}  one two" for i in range(len(cases))]
