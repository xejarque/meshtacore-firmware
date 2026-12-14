#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""List the Jentastic commits nobody has decided about yet.

Jentastic rebases and squashes between releases, so its commit hashes cannot be
tracked. A commit counts as reviewed when the ledger has its patch-id, or its
author date and subject (both survive a rebase that had to resolve conflicts).
Commits whose patch is already in our branch are skipped too.

The output is one ledger row per unreviewed commit, ready to paste.

Exit status: 0 when every commit is reviewed, 1 otherwise.
Procedure: docs/upstream/UPSTREAM_SYNC.md.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path
from typing import NamedTuple

PATCH_ID_LEN = 12
ROW_RE = re.compile(r"^\| (\d{4}-\d{2}-\d{2}) \| `([0-9a-f]+|-)` \| (.*?) \| ")


class Commit(NamedTuple):
    date: str
    patch_id: str
    subject: str

    def row(self, decision: str = "pendiente", reason: str = "sin revisar") -> str:
        subject = self.subject.replace("|", "\\|")
        return f"| {self.date} | `{self.patch_id}` | {subject} | {decision} | {reason} |"


def git(*args: str, stdin: str | None = None) -> str:
    return subprocess.run(["git", *args], check=True, capture_output=True, text=True,
                          input=stdin, errors="replace").stdout


def patch_ids(revisions: list[str]) -> dict[str, str]:
    """commit hash -> patch-id of every non-merge commit in the revision range."""
    patches = git("log", "--no-merges", "-p", "--no-color", *revisions)
    pairs = (line.split() for line in git("patch-id", "--stable", stdin=patches).splitlines())
    return {commit: patch[:PATCH_ID_LEN] for patch, commit in pairs}


def commits(revisions: list[str]) -> list[Commit]:
    ids = patch_ids(revisions)
    log = git("log", "--no-merges", "--reverse", "--format=%H%x09%as%x09%s", *revisions)
    fields = (line.split("\t", 2) for line in log.splitlines())
    return [Commit(date, ids.get(commit, "-"), subject) for commit, date, subject in fields]


def read_ledger(path: Path) -> tuple[set[str], set[tuple[str, str]]]:
    """The patch-ids and the (date, subject) pairs the ledger already has."""
    rows = [m for m in map(ROW_RE.match, path.read_text().splitlines()) if m] if path.is_file() else []
    ids = {m[2] for m in rows if m[2] != "-"}
    keys = {(m[1], m[3].replace("\\|", "|")) for m in rows}
    return ids, keys


def unreviewed(tag: str, base: str, ours: str, ledger: Path) -> list[Commit]:
    known_ids, known_keys = read_ledger(ledger)
    known_ids |= set(patch_ids([ours, f"^{base}"]).values())
    return [c for c in commits([tag, f"^{base}", f"^{ours}"])
            if c.patch_id not in known_ids and (c.date, c.subject) not in known_keys]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("tag", help="the Jentastic release to review (e.g. v2.8.301)")
    ap.add_argument("--base", required=True, help="the official release it is built on (e.g. upstream-v2.8.3)")
    ap.add_argument("--ours", default="HEAD", help="our branch")
    ap.add_argument("--ledger", default="docs/upstream/jentastic-ledger.md")
    args = ap.parse_args()

    pending = unreviewed(args.tag, args.base, args.ours, Path(args.ledger))
    for commit in pending:
        print(commit.row())
    print(f"{len(pending)} unreviewed commits in {args.tag}", file=sys.stderr)
    return 1 if pending else 0


if __name__ == "__main__":
    sys.exit(main())
