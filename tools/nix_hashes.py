#!/usr/bin/env python3
"""The releases of the Nix flake on the Getting started page (`make site` with NIX_RELEASES_URL; pages.yml).

    nix_hashes.py refresh URL [--build NAME]   update site/data/nix.json from URL/VERSION/SHA256SUMS
    nix_hashes.py mark SITE                    mark a built site that lacks an archive of the tree's release
    nix_hashes.py prune CACHE                  drop the marked builds from a cache, so they are built again

Each system gets the newest final release, not newer than the tree's VERSION, that has its archive. A system for which
no release can be read keeps the values of the checked-in file.
"""
import argparse
import base64
import hashlib
import http.client
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from collections.abc import Callable
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DATA = Path("site", "data", "nix.json")
MARK = ".nix-stale"
FINAL = re.compile(r"\d+\.\d+\.\d+")
SUM = re.compile(r"([0-9a-f]{64}) [ *](\S+)")
TIMEOUT = 30
BACKOFF = (2, 10)
MAX_BYTES = 65536


def version_key(version: str) -> tuple[int, ...]:
    return tuple(map(int, version.split(".")))


def tree_version(root: Path) -> str:
    """The X.Y.Z of VERSION, without a pre-release suffix."""
    return FINAL.match((root / "VERSION").read_text(encoding="utf-8").strip())[0]


def final_versions(root: Path, newest: str) -> list[str]:
    """The final release tags up to `newest`, newest first."""
    listed = subprocess.run(["git", "-C", str(root), "tag", "--list"], capture_output=True, text=True)
    found = [name for name in listed.stdout.split() if FINAL.fullmatch(name)]
    return sorted((v for v in found if version_key(v) <= version_key(newest)), key=version_key, reverse=True)


def sri(digest: str) -> str:
    return "sha256-" + base64.b64encode(bytes.fromhex(digest)).decode("ascii")


def parse_sums(text: str, version: str, platforms: list[str]) -> dict[str, str]:
    """The hash of each platform's archive in a SHA256SUMS; a line of another shape is reported and left out."""
    names = {f"agentica-{version}-{platform}.tar.gz": platform for platform in platforms}
    found = {}
    for line in text.splitlines():
        match = SUM.fullmatch(line)
        if not match:
            print(f"nix: {version}: ignored a SHA256SUMS line that is not a SHA-256 and a name: {line[:120]!r}")
        elif match[2] in names:
            found[names[match[2]]] = sri(match[1])
    return found


def choose(entries: list[dict], versions: list[str], fetch: Callable[[str], str | None]) -> dict[str, dict]:
    """The entries that the releases give, by system. `versions` is newest first; `fetch` returns the SHA256SUMS of one,
    None when it has none, and raises OSError or HTTPException when it cannot tell."""
    platforms = [entry["platform"] for entry in entries]
    found: dict[str, dict] = {}
    for version in versions:
        wanted = [e for e in entries
                  if e["system"] not in found and version_key(e["version"]) <= version_key(version)]
        if not wanted:
            break
        try:
            text = fetch(version)
        except (OSError, http.client.HTTPException) as error:
            report(f"nix: {version}: cannot read SHA256SUMS: {error}")
            break
        hashes = parse_sums(text, version, platforms) if text is not None else {}
        for entry in wanted:
            if entry["platform"] in hashes:
                found[entry["system"]] = {**entry, "version": version, "hash": hashes[entry["platform"]]}
    return found


def fetch_sums(base_url: str, version: str) -> str | None:
    url = f"{base_url.rstrip('/')}/{version}/SHA256SUMS"
    for delay in (*BACKOFF, None):
        try:
            with urllib.request.urlopen(url, timeout=TIMEOUT) as response:
                body = response.read(MAX_BYTES)
                if response.headers.get("Content-Length", str(len(body))) != str(len(body)):
                    raise http.client.IncompleteRead(body)
                return body.decode("ascii", "replace")
        except urllib.error.HTTPError as error:
            if error.code == 404:
                return None
            if delay is None or not (error.code >= 500 or error.code == 429):
                raise
        except (OSError, http.client.HTTPException):
            if delay is None:
                raise
        time.sleep(delay)


def read_data(root: Path) -> list[dict]:
    return json.loads((root / DATA).read_text(encoding="utf-8"))


def report(line: str) -> None:
    """To the log, and to the job summary of GitHub Actions: the site build keeps each tag's log to itself."""
    print(line)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as out:
            out.write(line + "\n\n")


def refresh(root: Path, base_url: str, build: str = "") -> None:
    entries = read_data(root)
    tree = tree_version(root)
    found = choose(entries, final_versions(root, tree), lambda version: fetch_sums(base_url, version))
    entries = [found.get(e["system"], e) for e in entries]
    (root / DATA).write_text(json.dumps(entries, indent=2) + "\n", encoding="utf-8")
    used = ", ".join("%s %s %s" % (e["system"], e["version"],
                                   "from the release" if e["system"] in found else "checked in") for e in entries)
    report(f"nix: {' '.join(filter(None, (tree, build)))}: {used}")


def mark(root: Path, site: Path) -> None:
    tree = tree_version(root)
    if any(entry["version"] != tree for entry in read_data(root)):
        (site / MARK).write_text("The Nix flake of this build lacks an archive of its release.\n", encoding="utf-8")


def prune(cache: Path) -> None:
    """With GITHUB_OUTPUT set, `entries` names what is left: pages.yml saves the cache only when that changed."""
    for found in cache.glob("*/" + MARK):
        print(f"nix: drop from the cache {found.parent.name}")
        shutil.rmtree(found.parent)
    output = os.environ.get("GITHUB_OUTPUT")
    if output:
        names = sorted(entry.name for entry in cache.glob("*"))
        with open(output, "a", encoding="utf-8") as out:
            out.write(f"entries={hashlib.sha256(' '.join(names).encode()).hexdigest()}\n")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("command", choices=("refresh", "mark", "prune"))
    parser.add_argument("target", help="the base URL, the built site or the cache folder")
    parser.add_argument("--build", default="", help="which build the summary line is for")
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    if args.command == "refresh":
        refresh(args.root, args.target, args.build)
    elif args.command == "mark":
        mark(args.root, Path(args.target))
    else:
        prune(Path(args.target))
    return 0


if __name__ == "__main__":
    sys.exit(main())
