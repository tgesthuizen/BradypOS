#!/usr/bin/env python3
"""Raise a component's CMakeLists.txt VERSION to the release it was last
edited under.

For a component directory (any directory with a tracked CMakeLists.txt
containing a project(... VERSION x.y.z) call) the release is derived from
git history: take the most recent commit touching the component, then the
earliest release tag containing that commit (git tag --contains). If no
tag contains the commit, the change happened after the last release and
the in-progress release passed via --release is used.

The VERSION in the component's CMakeLists.txt is raised if that release is
newer than the recorded VERSION. It is never lowered, and components whose
last edit is already covered by a release tag keep their VERSION.

Usage:
  tools/bump-component-version.py <component-dir>... [--release X.Y.Z] [--dry-run]
  tools/bump-component-version.py --all [--release X.Y.Z] [--dry-run]

--all iterates over every tracked CMakeLists.txt with a project VERSION
(the repo root included). Vendored trees (lib/newlib) and the standalone
emulator project are skipped.

Example, before tagging v0.2.0:
  tools/bump-component-version.py --all --release 0.2.0
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

# Vendored trees keep their upstream versioning; the standalone emulator
# project is not part of the BradypOS distribution.
SKIP_PREFIXES = ("lib/newlib", "lib/libyaml", "emulator")
VERSION_RE = re.compile(r"(\d+)\.(\d+)\.(\d+)")
PROJECT_RE = re.compile(r"project\s*\(([^)]*)\)", re.DOTALL)
PROJECT_VERSION_RE = re.compile(r"\bVERSION\s+(\d+\.\d+\.\d+)\b")


def git(root, *args):
    return subprocess.run(
        ["git", "-C", str(root), *args], capture_output=True, text=True, check=True
    ).stdout.strip()


def parse_version(text):
    m = VERSION_RE.fullmatch(text.strip())
    if not m:
        raise ValueError(f"not a x.y.z version: {text!r}")
    return tuple(int(g) for g in m.groups())


def repo_root():
    return Path(git(Path.cwd(), "rev-parse", "--show-toplevel"))


def find_components(root):
    """All tracked CMakeLists.txt files with a project(... VERSION ...)."""
    out = git(root, "ls-files", "**/CMakeLists.txt", "CMakeLists.txt")
    comps = []
    for rel in sorted(set(out.splitlines())):
        if any(rel == p or rel.startswith(p + "/") for p in SKIP_PREFIXES):
            continue
        text = (root / rel).read_text()
        m = PROJECT_RE.search(text)
        if m and PROJECT_VERSION_RE.search(m.group(1)):
            comps.append(rel)
    return comps


def current_version(cmake_path):
    m = PROJECT_RE.search(cmake_path.read_text())
    v = PROJECT_VERSION_RE.search(m.group(1))
    return v.group(1)


def set_version(cmake_path, old, new):
    text = cmake_path.read_text()
    m = PROJECT_RE.search(text)
    body = m.group(1)
    new_body = PROJECT_VERSION_RE.sub(f"VERSION {new}", body, count=1)
    assert new_body != body or old == new
    cmake_path.write_text(text[: m.start(1)] + new_body + text[m.end(1):])


def last_edit_release(root, comp_rel, next_release):
    """Release under which the component was last edited, or None if the
    component has no commits (then next_release applies)."""
    sha = git(root, "log", "-1", "--format=%H", "--", comp_rel)
    if not sha:
        return None, next_release
    tags = []
    for tag in git(root, "tag", "--contains", sha).splitlines():
        v = tag[1:] if tag.startswith("v") else tag
        if VERSION_RE.fullmatch(v):
            tags.append(v)
    if tags:
        earliest = min(tags, key=parse_version)
        return sha, earliest
    return sha, next_release  # edited after the last release


def process(root, comp_rel, next_release, dry_run):
    cmake_path = root / comp_rel
    comp_dir = str(cmake_path.parent)
    old = current_version(cmake_path)
    sha, release = last_edit_release(root, comp_dir, next_release)
    short = sha[:10] if sha else "no commits"
    if release is None:
        print(f"{comp_dir}: VERSION {old}, last edit {short}, "
              f"no --release given for untagged edits -> skipped")
        return False
    if parse_version(release) <= parse_version(old):
        print(f"{comp_dir}: VERSION {old} kept (last edit {short} "
              f"is in release {release})")
        return False
    action = "would raise" if dry_run else "raised"
    print(f"{comp_dir}: VERSION {old} -> {release} ({action}; last edit {short})")
    if not dry_run:
        set_version(cmake_path, old, release)
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dirs", nargs="*", help="component directories (e.g. usr/bsh)")
    ap.add_argument("--all", action="store_true",
                    help="process every tracked component CMakeLists.txt")
    ap.add_argument("--release", metavar="X.Y.Z",
                    help="in-progress release for edits not yet in any tag "
                         "(required for those)")
    ap.add_argument("--dry-run", action="store_true",
                    help="only show what would change")
    args = ap.parse_args()

    root = repo_root()
    if args.all:
        comps = find_components(root)
    else:
        if not args.dirs:
            ap.error("give component dirs or --all")
        comps = []
        for d in args.dirs:
            rel = str((root / d).resolve().relative_to(root) / "CMakeLists.txt")
            if not (root / rel).exists():
                ap.error(f"no CMakeLists.txt in {d}")
            comps.append(rel)

    changed = 0
    for rel in comps:
        if process(root, rel, args.release, args.dry_run):
            changed += 1
    print(f"{changed}/{len(comps)} component(s) "
          f"{'would be ' if args.dry_run else ''}updated")
    return 0


if __name__ == "__main__":
    sys.exit(main())
