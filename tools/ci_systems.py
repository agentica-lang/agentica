#!/usr/bin/env python3
"""The systems of the CI matrices: one table that platforms.yml and probe.yml both pick from.

    ci_systems.py platforms     the systems of a Platforms run, from EVENT (pull_request, push or workflow_dispatch),
                                NEEDED (true when a pull request's files need them) and TESTED (the systems whose
                                tree already passed, space separated; read on a push)
    ci_systems.py names         the platform names, space separated
    ci_systems.py tested TREE   `tested=<names>`: the systems with a live artifact `tested-<platform>-TREE` (GH_TOKEN and
                                GITHUB_REPOSITORY in the environment); a failed lookup counts as not tested
    ci_systems.py probe SPEC    the systems of a probe: SPEC is a comma or space separated list of platform names
                                and the shorthands linux, windows, macos and all; an unknown name exits 2

Each prints `matrix=<json>`, `count=N` and `all=true|false`, the lines a step appends to $GITHUB_OUTPUT, and the
names it picked on stderr.
"""
import json
import os
import re
import subprocess
import sys

SYSTEMS = [
    {"platform": "linux-x86_64", "runner": "ubuntu-latest", "make": "make", "python": "python3", "shell": "bash"},
    {"platform": "linux-arm64", "runner": "ubuntu-24.04-arm", "make": "make", "python": "python3", "shell": "bash"},
    {"platform": "windows-x86_64", "runner": "windows-2025", "make": "make", "python": "python", "shell": "msys2 {0}"},
    {"platform": "macos-x86_64", "runner": "macos-15-intel", "make": "gmake", "python": "python3", "shell": "bash"},
    {"platform": "macos-arm64", "runner": "macos-latest", "make": "gmake", "python": "python3", "shell": "bash"},
]
NAMES = [s["platform"] for s in SYSTEMS]

# Where a system does not run. A pull request skips these (macOS Intel is the slowest runner: it runs on a master push and
# by hand); a master push skips these too, whatever it has tested. Moving a name from the first to the second makes it
# manual only; emptying both puts it back everywhere.
NOT_ON_PULL_REQUESTS = ("macos-x86_64",)
NOT_ON_PUSH = ()


def platforms(event, needed=False, tested=()):
    """The systems of a Platforms run. A manual run takes all five. A pull request takes all but NOT_ON_PULL_REQUESTS
    when tools/ci_changes.py says its files need them (`needed`), and none otherwise. A master push takes the systems
    that are not in NOT_ON_PUSH and whose tree no earlier run passed (`tested`, see platforms.yml); a system that a
    pull request never runs is never skipped. Any other event (a manual run, an unset EVENT) takes all five: running
    too much is the safe mistake."""
    if event == "pull_request":
        return [s for s in SYSTEMS if needed and s["platform"] not in NOT_ON_PULL_REQUESTS]
    if event == "push":
        skipped = set(tested) - set(NOT_ON_PULL_REQUESTS)
        return [s for s in SYSTEMS if s["platform"] not in skipped and s["platform"] not in NOT_ON_PUSH]
    return list(SYSTEMS)


def count_artifacts(name):
    """How many live artifacts of the repository have this name (the GitHub API, through `gh`)."""
    answer = subprocess.run(
        ["gh", "api", f"repos/{os.environ['GITHUB_REPOSITORY']}/actions/artifacts?name={name}"],
        capture_output=True, text=True, check=True, timeout=60).stdout
    return sum(1 for artifact in json.loads(answer)["artifacts"] if not artifact["expired"])


def tested_platforms(tree, count=count_artifacts):
    """The systems that passed on this tree: an artifact `tested-<platform>-<tree>` is alive. A lookup that fails (the API
    down, a rate limit, a bad answer) counts as not tested, so the push runs the system. A system that a pull request
    never runs is not looked up."""
    found = []
    for name in NAMES:
        if name in NOT_ON_PULL_REQUESTS:
            continue
        try:
            alive = count(f"tested-{name}-{tree}") > 0
        except Exception as error:
            print(f"ci_systems.py: no answer for {name}: {error}", file=sys.stderr)
            alive = False
        if alive:
            found.append(name)
    return found


def probe(spec):
    """The systems a probe names, in table order; raises ValueError on an unknown name or an empty list."""
    wanted = set()
    for word in re.split(r"[\s,]+", spec.strip()):
        if not word:
            continue
        if word == "all":
            wanted.update(NAMES)
        elif word in ("linux", "windows", "macos"):
            wanted.update(n for n in NAMES if n.startswith(word + "-"))
        elif word in NAMES:
            wanted.add(word)
        else:
            raise ValueError(f"unknown system {word!r}: use {', '.join(NAMES)}, linux, windows, macos or all")
    if not wanted:
        raise ValueError("no system named")
    return [s for s in SYSTEMS if s["platform"] in wanted]


def output_lines(systems):
    return [f"matrix={json.dumps({'include': systems})}", f"count={len(systems)}",
            f"all={'true' if len(systems) == len(SYSTEMS) else 'false'}"]


def main(argv):
    if argv[:1] == ["platforms"] and len(argv) == 1:
        systems = platforms(os.environ.get("EVENT", ""), os.environ.get("NEEDED") == "true",
                            os.environ.get("TESTED", "").split())
    elif argv == ["names"]:
        print(" ".join(NAMES))
        return 0
    elif argv[:1] == ["tested"] and len(argv) == 2:
        print("tested=" + " ".join(tested_platforms(argv[1])))
        return 0
    elif argv[:1] == ["probe"] and len(argv) == 2:
        try:
            systems = probe(argv[1])
        except ValueError as error:
            print(f"ci_systems.py: {error}", file=sys.stderr)
            return 2
    else:
        print(__doc__, file=sys.stderr)
        return 2
    print("\n".join(output_lines(systems)))
    print("systems:", ", ".join(s["platform"] for s in systems) or "none", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
