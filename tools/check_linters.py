#!/usr/bin/env python3
"""check_linters.py - prove the python linter is actually looking at something.

A linter that runs on nothing passes.  `tools/sast.sh` already says this about
`gcc -fanalyzer` ("a pass that silently analyses nothing would be worse than
one that says so"), and the same is true of ruff: a config that switches the
wrong rules on, or a `ruff` that is not the one this tree expects, would report
"ok" on a tree full of defects and the gate would be a decoration.

So this seeds the witness.  Into a temporary directory it writes four small
files - one clean, three with exactly the kind of bug the rule set exists to
catch - and it fails if ruff does not report the three and only the three:

  * an undefined name            (F821, pyflakes)
  * a function closing over a loop variable   (B023, bugbear)
  * an import that is never used              (F401, pyflakes)

Exit code 0 when the linter behaves, 1 when it does not, and 0 with a note
when ruff is not installed at all (the same contract as the rest of
tools/sast.sh: a missing tool is skipped, never silently).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

# The rules are named explicitly rather than read from ruff.toml: this checks
# that *the linter works*, which has to be true whatever the config says.  (The
# config itself is checked by `tools/sast.sh` running ruff over the real tree.)
SEEDED = {
    "undefined_name.py": (
        ("def f():\n"
         "    return missing_name + 1\n"),        # F821
        "F821",
    ),
    "loop_closure.py": (
        ("fns = []\n"
         "for n in range(3):\n"
         "    fns.append(lambda: n)\n"          # B023
         "print(fns)\n"),
        "B023",
    ),
    "unused_import.py": (
        ("import os\n"
         "print('hello')\n"),                   # F401
        "F401",
    ),
    "clean.py": (
        ("import os\n"
         "print(os.getcwd())\n"),
        None,
    ),
}


def find_ruff():
    """ruff on PATH, or where tools/ci_deps.sh puts it (Debian has no package)."""
    exe = shutil.which("ruff")
    if exe:
        return exe
    local = os.path.expanduser("~/tools/ruff/ruff")
    if os.access(local, os.X_OK):
        return local
    return None


def main():
    ruff = find_ruff()
    if not ruff:
        print("check_linters: ruff not found (skipped - tools/ci_deps.sh ruff)")
        return 0

    rc = 0
    with tempfile.TemporaryDirectory(prefix="v9x-lint-") as tmp:
        for name, (src, _) in SEEDED.items():
            with open(os.path.join(tmp, name), "w", encoding="utf-8") as f:
                f.write(src)

        for name, (_, want) in SEEDED.items():
            out = subprocess.run(
                [ruff, "check", "--isolated", "--select", "F,B",
                 "--no-cache", "--output-format", "concise",
                 os.path.join(tmp, name)],
                capture_output=True, text=True).stdout
            # concise lines are `path:line:col: CODE message`; "All checks
            # passed!" is not one of them
            codes = {m.group(1) for m in re.finditer(
                r"^\S+:\d+:\d+: ([A-Z]+\d+)", out, re.M)}
            if want is None:
                if codes:
                    print(f"  {name}: expected a clean file, ruff said "
                          f"{sorted(codes)}")
                    rc = 1
                else:
                    print(f"  {name}: clean, as expected")
            elif want in codes:
                print(f"  {name}: {want} reported, as expected")
            else:
                print(f"  {name}: {want} NOT reported (ruff said "
                      f"{sorted(codes) or 'nothing'}) - the linter is not "
                      f"looking at this tree")
                rc = 1

    print("check_linters: " + ("PASS" if rc == 0 else "FAIL"))
    return rc


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
