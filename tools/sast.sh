#!/bin/bash
# sast.sh - static checks: generic analysers plus the project's own checks.
#
#   tools/sast.sh          # everything that is installed
#   tools/sast.sh --quick  # only the cheap ones (python syntax + the ruff
#                          # lint, the pitfall rules, the docs, the images,
#                          # the test wiring)
#
# Two languages have a real linter here and each has its section below: the C
# code (cppcheck, gcc -fanalyzer) and the Python (ruff, configured by
# ruff.toml).  The shell scripts have shellcheck.  A tool that is not
# installed is skipped with a note, never silently.
#
# Tools that are not installed are skipped with a note, so this runs on a bare
# box as well as in CI.  The three checks that need nothing but python3 -
# tools/check_pitfalls.py (the rules that each came out of a real bug),
# tools/check_images.py (what a loader will see in what the build produced)
# and tools/check_tests.py (the suite's own wiring) - always run, because a
# clean checkout is exactly where they are worth the most.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1
rc=0
quick=0
[ "${1:-}" = "--quick" ] && quick=1

note() { printf '  %-22s %s\n' "$1" "$2"; }
failed() { note "$1" "FAILED"; rc=1; }

echo "=== static checks ==="

# 1. our own pitfall rules (always)
python3 tools/check_pitfalls.py || rc=1

# 2. python syntax of the test rigs and the tools
if command -v python3 > /dev/null; then
    if python3 -m py_compile tests/*.py tools/*.py 2> /tmp/pyc.err; then
        note "python -m py_compile" "ok"
    else
        cat /tmp/pyc.err
        failed "python -m py_compile"
    fi
fi

# 2b. the documents still name files that exist, and every page is linked
if python3 tools/check_docs.py --strict > /tmp/docs.txt 2>&1; then
    note "docs check" "ok"
else
    cat /tmp/docs.txt
    failed "docs check"
fi

# 2c. what a *loader* sees in what the build produced: a .SYS is a device
#     header at offset 0, an image ends where its _resident_end says, a .MPD
#     is a PE and a .VXD is an LE
if python3 tools/check_images.py > /tmp/images.txt 2>&1; then
    note "image check" "$(tail -1 /tmp/images.txt)"
else
    cat /tmp/images.txt
    failed "image check"
fi

# 2d. the suite's own wiring: a test that is never called cannot fail
if python3 tools/check_tests.py > /tmp/tests.txt 2>&1; then
    note "test wiring" "$(tail -1 /tmp/tests.txt)"
else
    cat /tmp/tests.txt
    failed "test wiring"
fi

# 2e. python: ruff, over the test rigs and the tools.  The rule set lives in
#     ruff.toml (next to the reason for each family and each rule that is off),
#     and it is the *bug* families - an undefined name, a value computed and
#     thrown away, an f-string with the wrong braces, a closure over a loop
#     variable, a missing comma that looks like concatenation.  The rigs are
#     the longest files in the tree and python3 had no linter at all before
#     this, only py_compile above.  The binary may be on PATH or in the place
#     tools/ci_deps.sh puts it, since Debian has no ruff package.
RUFF=""
if command -v ruff > /dev/null; then
    RUFF=ruff
elif [ -x "$HOME/tools/ruff/ruff" ]; then
    RUFF="$HOME/tools/ruff/ruff"
fi
if [ -n "$RUFF" ]; then
    if "$RUFF" check --output-format concise > /tmp/ruff.txt 2>&1; then
        note "ruff" "ok ($("$RUFF" --version 2> /dev/null | awk '{print $2}'))"
    else
        cat /tmp/ruff.txt
        failed "ruff"
    fi
else
    note "ruff" "not installed (skipped - tools/ci_deps.sh ruff)"
fi

# 2f. and the linter is itself checked.  A linter that runs over nothing
#     passes, which is the one way a gate turns into a decoration - so ruff is
#     run over four short files that carry exactly the bugs the rule set exists
#     to catch (an undefined name, a closure over a loop variable, an unused
#     import, and one clean file that must stay clean).  It skips itself when
#     ruff is not installed, like everything else here.
if python3 tools/check_linters.py > /tmp/linters.txt 2>&1; then
    note "linter self-test" "$(tail -1 /tmp/linters.txt)"
else
    cat /tmp/linters.txt
    failed "linter self-test"
fi

if [ "$quick" = 1 ]; then
    echo "=== static checks: $([ $rc = 0 ] && echo PASS || echo FAIL) (quick) ==="
    exit $rc
fi

# 3. shell scripts
if command -v shellcheck > /dev/null; then
    if shellcheck -S warning tools/*.sh tests/*.sh 2>&1 | grep -q .; then
        shellcheck -S warning tools/*.sh tests/*.sh || rc=1
    else
        note "shellcheck" "ok"
    fi
else
    note "shellcheck" "not installed (skipped)"
fi

# 4. C: cppcheck over every C file in the tree.  It is the only analyser that
#    reads the 16-bit Watcom code at all, and --force makes it look at all
#    configurations, which is what catches the arena macro variants.  The list
#    of *directories* is discovered rather than written out, so a new one
#    cannot end up unlinted (win9x/gpu, win9x/9p and win9x/test were, until
#    this list stopped being hand written).
if command -v cppcheck > /dev/null; then
    dirs=$(git ls-files '*.c' 2>/dev/null | xargs -r -n1 dirname | sort -u | tr '\n' ' ')
    if [ -z "$dirs" ]; then
        dirs="dos win9x"
    fi
    out=$(cppcheck --quiet --force --enable=warning,portability \
        --inline-suppr --error-exitcode=0 \
        -I dos/inc -I win9x/inc \
        --suppress=missingIncludeSystem \
        --suppress=unusedFunction \
        $dirs 2>&1)
    if printf '%s' "$out" | grep -qE "error|warning"; then
        printf '%s\n' "$out" | head -40
        failed "cppcheck"
    else
        note "cppcheck" "ok ($(printf '%s' "$dirs" | wc -w) source dir(s))"
    fi
else
    note "cppcheck" "not installed (skipped)"
fi

# 5. gcc as a second, stricter opinion on the C itself.  It cannot *build*
#    this code (it does not have Watcom's __cdecl, its `pragma aux`, or a
#    16-bit int), so the Watcom keywords are defined away and this is a syntax
#    and warning pass with path analysis added (-fanalyzer), over the files it
#    can parse.  The files that need the closed DDK or a Watcom header are
#    counted as skipped: a pass that silently analyses nothing would be worse
#    than one that says so.
if command -v gcc > /dev/null; then
    checked=0
    skipped=0
    watcom=0
    bad=0
    for f in $(git ls-files '*.c' 2>/dev/null); do
        case "$f" in dos/*|win9x/*) ;; *) continue ;; esac
        out=$(gcc -fsyntax-only -fanalyzer -std=gnu99 \
              -D__cdecl= -D__far= -D__int64="long long" \
              -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
              -Wno-unknown-pragmas -Wno-unused-but-set-variable \
              -I dos/inc -I win9x/inc "$f" 2>&1)
        if printf '%s' "$out" | grep -q "fatal error"; then
            skipped=$((skipped + 1))
            continue
        fi
        checked=$((checked + 1))
        # The one thing gcc calls an error here that is a Watcom *extension*
        # and not a bug: a VxD's DDB carries `(u32)Vxd_Control_Entry` in a
        # static initializer, i.e. a function address cast to an integer,
        # which gcc does not accept and Watcom does.  Everything else is
        # reported.
        errs=$(printf '%s\n' "$out" | grep -E "error:|\[-Wanalyzer" | \
               grep -v "initializer element is not constant")
        if printf '%s' "$out" | grep -q "initializer element is not constant"; then
            watcom=$((watcom + 1))
        fi
        if [ -n "$errs" ]; then
            printf '  %s\n' "$f"
            printf '%s\n' "$errs" | head -6
            bad=$((bad + 1))
        fi
    done
    if [ "$bad" = 0 ]; then
        note "gcc -fanalyzer" \
             "ok ($checked file(s); $skipped need the DDK or a Watcom header, $watcom use a Watcom-only initializer)"
    else
        failed "gcc -fanalyzer ($bad file(s), see above)"
    fi
fi

# 6. no secrets, no keys, no user paths in the tree
if grep -rInE "(ProductKey=[A-Z0-9]{5}-|BEGIN [A-Z ]*PRIVATE KEY)" \
        --exclude-dir=.git --exclude-dir=build . > /tmp/secrets.txt 2>/dev/null; then
    if [ -s /tmp/secrets.txt ]; then
        echo "  possible secret in the tree:"
        head -5 /tmp/secrets.txt
        rc=1
    fi
fi
note "secret scan" "ok"

echo "=== static checks: $([ $rc = 0 ] && echo PASS || echo FAIL) ==="
exit $rc
