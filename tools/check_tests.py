#!/usr/bin/env python3
"""check_tests.py - the test suite's own wiring.

A test that is never called is a test that cannot fail, and a name in the
default list with no function behind it fails *silently*:

    --- v9pfat ---
    tests/run_all.sh: line 362: t_v9pfat: command not found

That is a real line from this suite (the default list says `9pfat` and someone
typed `v9pfat`) - and the run still said "PASS" for everything it did run.  The
build script had the same class of bug once: `tests/run_all.sh` builds with
`tools/build_dos.sh all`, and VNET.SYS and PKTTEST.EXE were missing from that
list, so the packet-driver test ran a three-day-old image.

So this checks the wiring, not the drivers:

  * every test in the default list has a `t_<name>()` function;
  * every `t_<name>()` function is in the default list, or is named on a line
    that says it is not ("not in the default list" - the console test is);
  * every `expect` names at least one pattern, and no pattern is empty (an
    empty pattern matches always, which is a test that cannot fail);
  * every artefact a test loads is named in tools/build_dos.sh, and every
    `.SYS` a test loads is built by a function that the script's `all` case
    actually calls;
  * every tests/e2e_*.txt is used by a test (an orphan fixture is a test that
    was deleted and left its data behind).

    tools/check_tests.py
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUN_ALL = os.path.join(ROOT, "tests", "run_all.sh")
BUILD_SH = os.path.join(ROOT, "tools", "build_dos.sh")

problems = []
notes = []


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def main():
    if not os.path.exists(RUN_ALL):
        print("check_tests: no tests/run_all.sh")
        return 1

    suite = read(RUN_ALL)
    build = read(BUILD_SH)

    m = re.search(r'wanted="\$\{\*:-([^}]*)\}"', suite)
    if not m:
        print("error:   tests/run_all.sh: no `wanted=\"${*:-...}\"` default list")
        return 1
    wanted = m.group(1).split()

    defined = set(re.findall(r"^t_([A-Za-z0-9_]+)\(\)", suite, re.M))

    # every test in the list has a function (and nobody misnamed one)
    for t in wanted:
        if t not in defined:
            problems.append("run_all.sh: the default list has `%s` but there is "
                            "no t_%s() function" % (t, t))

    # ... and every function is either in the list or says why it is not
    excluded_lines = [ln for ln in suite.split("\n")
                      if "not in the default list" in ln]
    for t in sorted(defined):
        if t in wanted:
            continue
        if any(re.search(r"\b%s\b" % re.escape(t), ln) for ln in excluded_lines):
            notes.append("t_%s() is deliberately out of the default list" % t)
            continue
        problems.append("run_all.sh: t_%s() exists but is not in the default "
                        "list (and nothing says it should not be)" % t)

    # an expect with no pattern, or with an empty one, cannot fail
    for i, line in enumerate(suite.split("\n"), 1):
        if (re.match(r"\s*expect\s+\S+\s*$", line)
                or ('expect ' in line
                    and re.search(r'expect\s+\S+\s+"\s*"', line))):
            problems.append("run_all.sh:%d: this expect has no usable pattern"
                            % i)

    # every artefact a test loads is one of ours, and a .SYS is built by a
    # function the `all` case calls
    all_case = re.search(r"^all\)(.*?)^\s*;;", build, re.M | re.S)
    all_case = all_case.group(1) if all_case else ""
    # only the files a test *loads into the guest* (--file): the other
    # "$BUILD/..." mentions are data the test makes itself (a fixture, a
    # screenshot), which no build script produces by design
    for art in sorted(set(re.findall(r'--file "\$BUILD/([A-Za-z0-9_.]+)"', suite))):
        stem = os.path.splitext(art)[0]
        if art not in build and stem not in build:
            problems.append("run_all.sh loads %s, which tools/build_dos.sh "
                            "does not build" % art)
            continue
        if art.endswith(".sys"):
            fn = re.search(r"build_\w+\(\)\s*\{(?:(?!\n\}).)*?name \"\$BUILD/%s\"" % re.escape(art),
                           build, re.S)
            if fn:
                name = re.match(r"(build_\w+)\(\)", fn.group(0)).group(1)
                if name not in all_case:
                    problems.append("run_all.sh loads %s, built by %s(), which "
                                    "the `all` case does not call (the suite "
                                    "builds with `all`)" % (art, name))

    # an orphan fixture is a deleted test's data
    for root, _dirs, names in os.walk(os.path.join(ROOT, "tests")):
        for n in names:
            if n.startswith("e2e_") and n.endswith(".txt"):
                if n not in suite:
                    problems.append("tests/%s is not used by run_all.sh" % n)

    for n in notes:
        print("  " + n)
    for p in problems:
        print("error:   " + p)
    print("check_tests: %d test(s) wired, %d error(s)" % (len(wanted),
                                                          len(problems)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
