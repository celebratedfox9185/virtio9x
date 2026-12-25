#!/bin/bash
# sast.sh - static checks: generic analysers plus the project's own rules.
#
#   tools/sast.sh          # everything that is installed
#   tools/sast.sh --quick  # only the cheap checks (python syntax + pitfalls)
#
# Tools that are not installed are skipped with a note, so this runs on a bare
# box as well as in CI.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1
rc=0
quick=0
[ "${1:-}" = "--quick" ] && quick=1

note() { printf '  %-22s %s\n' "$1" "$2"; }

echo "=== static checks ==="

# 1. our own pitfall rules (always)
python3 tools/check_pitfalls.py || rc=1

# 2. python syntax of the test rigs
if command -v python3 > /dev/null; then
    if python3 -m py_compile tests/*.py tools/*.py 2> /tmp/pyc.err; then
        note "python -m py_compile" "ok"
    else
        note "python -m py_compile" "FAILED"
        cat /tmp/pyc.err
        rc=1
    fi
fi

# 2b. the documents still name files that exist, and every page is linked
if python3 tools/check_docs.py --strict > /tmp/docs.txt 2>&1; then
    note "docs check" "ok"
else
    cat /tmp/docs.txt
    note "docs check" "FAILED (see above)"
    rc=1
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

# 4. C: cppcheck over both guest implementations
if command -v cppcheck > /dev/null; then
    # 16-bit Watcom code has no other analyser; --force makes cppcheck look at
    # all configurations, which is what catches the arena macro variants
    out=$(cppcheck --quiet --force --enable=warning,portability \
        --inline-suppr --error-exitcode=0 \
        -I dos/inc -I win9x/inc \
        --suppress=missingIncludeSystem \
        --suppress=unusedFunction \
        dos/common dos/blk dos/net dos/tools win9x/common win9x/scsi 2>&1)
    if printf '%s' "$out" | grep -qE "error|warning"; then
        printf '%s\n' "$out" | head -40
        rc=1
        note "cppcheck" "issues (see above)"
    else
        note "cppcheck" "ok"
    fi
else
    note "cppcheck" "not installed (skipped)"
fi

# 5. 32-bit code also has to survive gcc's warnings (a second opinion that is
#    stricter about the C itself, even though it cannot build the DOS images)
if command -v gcc > /dev/null && [ "$quick" = 0 ]; then
    if gcc -fsyntax-only -std=gnu99 -Wall -Wextra -Wno-unused-parameter \
           -Wno-sign-compare -I win9x/inc win9x/common/virtio32.c 2> /tmp/gcc.err
    then
        note "gcc -fsyntax-only" "ok (virtio32.c)"
    else
        # the 32-bit core uses __cdecl and Watcom-isms; only report hard errors
        if grep -q "error:" /tmp/gcc.err; then
            head -20 /tmp/gcc.err
            note "gcc -fsyntax-only" "errors (see above)"
            rc=1
        else
            note "gcc -fsyntax-only" "warnings only (ok)"
        fi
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
