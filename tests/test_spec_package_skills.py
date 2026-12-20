"""Package skills through the CLI, with a local git remote."""
import json
import tomllib

from tests.package_support import command, git, no_git_path, plain, remotes, ws  # noqa: F401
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
    assert json.loads(command(ws, remotes, "skills", "db", ref)[0].stdout)["text"] == FILES["skills/demo/" + ref]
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
    for _ in range(2):
        assert plain(ws, remotes, "install", PATH=offline).code == 0
        assert not extra.exists()
    listed = json.loads(plain(ws, remotes, "skills", "--json").stdout)
    assert listed[0]["skills"] == [{"selector": "db", "description": "A guide"}]
    root.rename(ws.project / "away")
    problem = command(ws, remotes, "skills")[1]
    assert problem["code"] == "CHECK-IMPORT-PACKAGE" and "agentica install" in problem["help"]


def test_path_skills_are_live_and_confined(ws, remotes):
    root = ws.project / "local"
    lay_out(root, {"a.agc": "# module\n", "agentica.toml": 'name = "db"\n'})
    ws.write_manifest({"db": {"path": "local"}})
    assert plain(ws, remotes, "update").code == 0
    fallback = plain(ws, remotes, "skills", "db").stdout
    assert "agentica doc " in fallback and "a.agc" in fallback
    lay_out(root, {SKILL: GUIDE, "skills/orm/SKILL.md": "# Tables\n", "skills/orm/x.agc": "# code\n"})
    listed = plain(ws, remotes, "skills", "db").stdout
    assert "db/orm" in listed and "db/demo" in listed
    assert plain(ws, remotes, "skills", "db/orm").stdout == "db@path\n# Tables\n"
    assert command(ws, remotes, "skills", "db", "SKILL.md")[0].code == 2
    for file in ("../demo/SKILL.md", str(root / SKILL), "x.agc", "a\\b.md", "C:x.md"):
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
