#!/bin/bash
# install_hooks.sh - put the fast static checks in front of a commit.
#
# Git does not version hooks, so a fresh clone has none and the checks this
# tree cares about only run when someone remembers.  The hook installed here is
# the *fast* subset - tools/sast.sh --quick: the project's own pitfall rules,
# the python linter (ruff, when it is installed), the documentation check, the
# image check and the test wiring.  That is a couple of seconds, which is the
# only reason a pre-commit hook is worth having; anything slower belongs in
# `make check` and in CI.
#
#   tools/install_hooks.sh              # install (or replace) the hook
#   tools/install_hooks.sh --uninstall  # take it out again
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
HOOK="$ROOT/.git/hooks/pre-commit"

if [ "${1:-}" = "--uninstall" ]; then
    if [ -f "$HOOK" ] && grep -q "install_hooks.sh" "$HOOK"; then
        rm -f "$HOOK"
        echo "removed $HOOK"
    else
        echo "no hook installed by this script (nothing to remove)"
    fi
    exit 0
fi

if [ ! -d "$ROOT/.git/hooks" ]; then
    echo "$ROOT is not a git checkouter with a .git/hooks directory" >&2
    exit 1
fi

cat > "$HOOK" <<'EOF'
#!/bin/bash
# installed by tools/install_hooks.sh - the fast checks only.
# `tools/install_hooks.sh --uninstall` takes it out again.
root=$(git rev-parse --show-toplevel 2>/dev/null) || exit 0
[ -x "$root/tools/sast.sh" ] || exit 0
exec bash "$root/tools/sast.sh" --quick
EOF
chmod +x "$HOOK"
echo "installed $HOOK (tools/sast.sh --quick)"
echo "it also checks the commit identity: see tools/check_pitfalls.py rule 10."
