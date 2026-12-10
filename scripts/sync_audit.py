#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Adapted from ZephtaCore zephcore/scripts/sync_audit.py (MIT): LICENSES/MIT-ZephCore.txt.
"""Check that an upstream sync kept every line the fork and upstream added.

git diff --stat shows which files differ, not which lines went missing inside a
file that still exists. This compares two lines of history:

  old base (upstream the fork was on) -> old fork   : what the fork added
  old base                            -> new base   : what upstream added
  new fork (the sync candidate)                     : must hold both

and reports:
  - fork files missing from the new fork,
  - lines the fork added that the new fork no longer has,
  - lines upstream added that the new fork no longer has,
  - Unity test cases (suite/function) the old fork added, or the new base has, missing in the new fork.

A line counts as kept when the same file in the new fork has it, or, for a file
that is no longer at that path, when any file of the new fork has it ("moved").
Whitespace is normalised; blank, punctuation-only and (unless --comments)
comment-only lines are skipped. Exceptions go in the allow file, one per line
(the substring may contain "|", the glob and the reason may not):

  file   | <path glob> | -           | <reason>   a fork file that is gone
  line   | <path glob> | <substring> | <reason>   a fork line that is gone (- = any)
  upline | <path glob> | <substring> | <reason>   an upstream line the fork replaces
  test   | -           | <substring> | <reason>   a test case that is gone

The allow file belongs to one sync: start it empty for the next one.
Procedure: docs/upstream/UPSTREAM_SYNC.md.

Exit status: 0 when nothing is reported, 1 otherwise.
"""
from __future__ import annotations

import argparse
import fnmatch
import re
import subprocess
import sys
from pathlib import Path

TEST_RE = re.compile(r"^[^:]+:test/([^/]+)/[^:]*:\s*RUN_TEST\(\s*(\w+)")
# `#` starts a comment only outside C and C++, where it starts the preprocessor lines an audit must not miss.
C_SUFFIXES = (".c", ".cc", ".cpp", ".h", ".hpp", ".ino", ".ld", ".proto", ".js", ".mjs", ".ts")
C_COMMENT_RE = re.compile(r"^(//|/\*|\*/|\*(\s|$))")
OTHER_COMMENT_RE = re.compile(r"^(#|;|//|<!--)")


def git(*args: str) -> str:
	return subprocess.run(["git", *args], check=True, capture_output=True, text=True,
			      errors="replace").stdout


def norm(line: str) -> str:
	return " ".join(line.split())


def code(line: str) -> str:
	"""The line without trailing comments or whitespace, so a reworded fence still matches."""
	line = re.sub(r"/\*.*?\*/", "", line)
	line = re.sub(r"(^|\s)//.*$", "", line)
	return "".join(line.split())


def significant(path: str, line: str, comments: bool) -> bool:
	if len(line) < 4 or not re.search(r"[A-Za-z0-9]", line):
		return False
	comment = C_COMMENT_RE if path.endswith(C_SUFFIXES) else OTHER_COMMENT_RE
	return comments or not comment.match(line)


def contains(lines: set[str], line: str) -> bool:
	return line in lines or bool(code(line) and code(line) in lines)


def added_lines(old: str, new: str) -> dict[str, list[str]]:
	"""path -> normalised lines added from old to new (no renames)."""
	out: dict[str, list[str]] = {}
	path = None
	for raw in git("diff", "-U0", "--no-renames", "--no-color", old, new).splitlines():
		if raw.startswith("+++ "):
			path = None if raw == "+++ /dev/null" else raw[6:]
		elif raw.startswith("+") and path and not raw.startswith("+++"):
			out.setdefault(path, []).append(norm(raw[1:]))
	return out


class Tree:
	"""Text files of one commit, read on demand."""

	def __init__(self, ref: str):
		self.ref = ref
		self.paths = set(git("ls-tree", "-r", "--name-only", ref).splitlines())
		self._lines: dict[str, set[str]] = {}
		self._all: set[str] | None = None

	def lines(self, path: str) -> set[str]:
		if path not in self._lines:
			if path not in self.paths:
				self._lines[path] = set()
			else:
				blob = subprocess.run(["git", "show", f"{self.ref}:{path}"], capture_output=True).stdout
				self._lines[path] = set() if b"\0" in blob else {
					k for l in blob.decode("utf-8", "replace").splitlines()
					for k in (norm(l), code(l)) if k}
		return self._lines[path]

	def all_lines(self) -> set[str]:
		if self._all is None:
			self._all = set()
			for p in self.paths:
				self._all |= self.lines(p)
		return self._all


def test_names(ref: str) -> set[str]:
	"""suite/function of every Unity test case registered with RUN_TEST at ref."""
	grep = subprocess.run(["git", "grep", "-E", r"^[[:space:]]*RUN_TEST\(", ref, "--", "test"],
			      capture_output=True, text=True, errors="replace").stdout
	return {f"{m[1]}/{m[2]}" for m in map(TEST_RE.match, grep.splitlines()) if m}


def parse_rule(raw: str) -> tuple[str, str, str]:
	"""(kind, glob, substring) of one allow line. The substring is C code, so it may contain pipes."""
	parts = raw.split("|", 2)
	if len(parts) == 3 and "|" in parts[2]:
		kind, glob = parts[0].strip(), parts[1].strip()
		substring = parts[2].rsplit("|", 1)[0].strip()
		if kind in ("file", "line", "upline", "test") and substring:
			return kind, glob, substring
	sys.exit(f"bad allow rule: {raw}")


def load_allow(path: Path) -> list[tuple[str, str, str]]:
	rules = []
	if path.is_file():
		for raw in path.read_text().splitlines():
			if not raw.strip() or raw.lstrip().startswith("#"):
				continue
			rules.append(parse_rule(raw))
	return rules


def allowed(rules, kind: str, path: str = "-", text: str = "-") -> bool:
	for k, glob, sub in rules:
		if k != kind:
			continue
		if glob != "-" and not fnmatch.fnmatch(path, glob):
			continue
		if sub != "-" and sub not in text:
			continue
		return True
	return False


def main() -> int:
	ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	ap.add_argument("--old-base", required=True, help="upstream commit the old fork was built on")
	ap.add_argument("--old-fork", required=True, help="the fork before the sync (e.g. origin/main)")
	ap.add_argument("--new-base", required=True, help="the upstream release (e.g. upstream-v2.8.3)")
	ap.add_argument("--new-fork", default="HEAD", help="the sync candidate")
	ap.add_argument("--allow", default="docs/upstream/sync-audit-allow.txt")
	ap.add_argument("--comments", action="store_true", help="also report comment-only lines")
	ap.add_argument("--show-moved", action="store_true", help="list lines found only in another file")
	args = ap.parse_args()

	rules = load_allow(Path(args.allow))
	new = Tree(args.new_fork)
	problems = 0

	fork_status = git("diff", "--name-status", "--no-renames", args.old_base, args.old_fork).splitlines()
	missing_files = [p for st, p in (l.split("\t", 1) for l in fork_status)
			 if st == "A" and p not in new.paths and not allowed(rules, "file", p)]
	if missing_files:
		print(f"== fork files missing from {args.new_fork} ({len(missing_files)})")
		for p in missing_files:
			print(f"  {p}")
		problems += len(missing_files)

	for title, old, newer, kind in (("fork", args.old_base, args.old_fork, "line"),
					("upstream", args.old_base, args.new_base, "upline")):
		lost: dict[str, list[str]] = {}
		moved = 0
		for path, lines in sorted(added_lines(old, newer).items()):
			here = new.lines(path)
			for line in dict.fromkeys(lines):
				if not significant(path, line, args.comments) or contains(here, line):
					continue
				# Only a file that is gone can have moved: a copy elsewhere does not replace a line dropped here.
				if path not in new.paths and contains(new.all_lines(), line):
					moved += 1
					if args.show_moved:
						lost.setdefault(path, []).append("(moved) " + line)
					continue
				if not allowed(rules, kind, path, line):
					lost.setdefault(path, []).append(line)
		count = sum(1 for v in lost.values() for l in v if not l.startswith("(moved)"))
		print(f"== {title} lines not in {args.new_fork}: {count} (found in another file: {moved})")
		for path, lines in lost.items():
			print(f"  {path}")
			for line in lines:
				print(f"    {line[:150]}")
		problems += count

	have = test_names(args.new_fork)
	old_base = test_names(args.old_base)
	for title, ref in (("fork", args.old_fork), ("upstream", args.new_base)):
		cases = test_names(ref)
		if title == "fork":  # only the cases the fork added; upstream renames its own
			cases -= old_base
		gone = sorted(n for n in cases - have if not allowed(rules, "test", "-", n))
		print(f"== {title} test cases not in {args.new_fork}: {len(gone)}")
		for name in gone:
			print(f"  {name}")
		problems += len(gone)

	return 1 if problems else 0


if __name__ == "__main__":
	sys.exit(main())
