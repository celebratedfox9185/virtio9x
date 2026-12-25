#!/usr/bin/env python3
"""
check_docs.py - the documents name files; this says whether those files exist.

The pack's docs are written as evidence rather than as prose: almost every
paragraph points at the file the claim lives in (`dos/common/vfat.c`,
`docs/dos-9p.md` §8, `tools/vxdpost.py`).  That is what makes them useful and
also what makes them rot - a file gets renamed or a driver is added and the page
that described the tree keeps describing the old one.

    tools/check_docs.py            # check README.md, STATUS.md, docs/*.md
    tools/check_docs.py --strict   # a missing file is an error, not a warning

What counts as a path: an inline `code span` that starts with one of the tree's
own top-level directories and looks like a file or a directory.  Everything a
sentence may legitimately name without the tree having it is skipped:

    * globs, placeholders and shell words  (`build/*.vxd`, `~/ddk/win98ddk`,
      `$WATCOM/h`, `WINDOWS\\SYSTEM`, `PCI\\VEN_1AF4...`)
    * a span with a space in it (that is a command, not a path)
    * paths under build/ or images/ (produced by a run, not in the tree)

A path in the *tree* that does not exist is reported with the file and line
that names it, which is the fix the reader needs.
"""
import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# top-level directories whose contents are in the tree and must exist
TOPDIRS = ("docs", "dos", "win9x", "tests", "tools")

# code spans that start with one of these look like paths but are not files in
# the tree: build output, the machine image, and the 9x paths a sentence quotes
ALLOW_MISSING = {
    "build", "images",
}

SPAN = re.compile(r"`([^`\n]+)`")


def looks_like_path(span):
    s = span.strip()
    if not s or " " in s or any(c in s for c in "*?<>$%{}|\\\"'=:"):
        return False
    if s.startswith(("~/", "/", "./", "::")):
        return False
    if "(" in s or ")" in s:
        return False
    top = s.split("/")[0]
    if top not in TOPDIRS:
        return False
    return True


def check_file(path, docs_seen):
    problems = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for n, line in enumerate(f, 1):
            for span in SPAN.findall(line):
                if not looks_like_path(span):
                    continue
                rel = span.rstrip(".,;")
                full = os.path.join(ROOT, rel)
                if os.path.exists(full):
                    if rel.startswith("docs/") and rel.endswith(".md"):
                        docs_seen.add(rel)
                    continue
                problems.append((path, n, rel))
    return problems


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--strict", action="store_true",
                    help="a missing path fails the check (default: report only)")
    args = ap.parse_args()

    files = [os.path.join(ROOT, "README.md"), os.path.join(ROOT, "STATUS.md")]
    docs_dir = os.path.join(ROOT, "docs")
    if os.path.isdir(docs_dir):
        files += [os.path.join(docs_dir, f) for f in sorted(os.listdir(docs_dir))
                  if f.endswith(".md")]
    files = [f for f in files if os.path.exists(f)]

    docs_seen = set()
    problems = []
    for f in files:
        problems += check_file(f, docs_seen)

    # every page in docs/ has to be reachable from the README's Docs table,
    # or nobody will read it
    orphan = sorted(set(os.path.relpath(os.path.join(docs_dir, f), ROOT)
                        for f in os.listdir(docs_dir)
                        if f.endswith(".md")) - docs_seen)

    print("=== documentation check ===")
    print("  files checked   %d" % len(files))
    for path, n, rel in problems:
        print("  MISSING %s:%d -> %s" % (os.path.relpath(path, ROOT), n, rel))
    for rel in orphan:
        print("  UNLINKED %s is not named by README.md" % rel)
    bad = len(problems) + len(orphan)
    print("=== %d issue(s) ===" % bad)
    if args.strict and bad:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
