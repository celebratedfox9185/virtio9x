#!/bin/bash
# ci_deps.sh - fetch the build and test prerequisites into ~/tools and ~/dl.
#
# Idempotent: whatever is already there is kept.  Everything comes from public
# sources (OpenWatcom release, FreeDOS floppy edition), so a CI runner needs no
# private assets:
#
#   tools/ci_deps.sh          # fetch everything
#   tools/ci_deps.sh ruff     # only the python linter (the sast job needs
#                             # nothing else)
#   tools/ci_deps.sh check    # only report what is missing
set -u

TOOLS=${TOOLS:-$HOME/tools}
DL=${DL:-$HOME/dl}
OW_VER=${OW_VER:-Last-CI-build}
FREEDOS_URL=${FREEDOS_URL:-https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/distributions/1.3/official/FD13-FloppyEdition.zip}
# ruff is one static binary, published per release; the tarball unpacks to a
# single top-level directory named after the target triple
RUFF_TRIPLE=${RUFF_TRIPLE:-x86_64-unknown-linux-musl}
RUFF_URL=${RUFF_URL:-https://github.com/astral-sh/ruff/releases/latest/download/ruff-$RUFF_TRIPLE.tar.gz}

missing() {
    local m=""
    [ -x "$TOOLS/ow/binl/wcc" ] || m="$m openwatcom"
    command -v nasm > /dev/null || m="$m nasm"
    command -v qemu-system-i386 > /dev/null || m="$m qemu"
    command -v python3 > /dev/null || m="$m python3"
    { command -v mcopy > /dev/null || [ -x "$TOOLS/sysroot/usr/bin/mcopy" ]; } || m="$m mtools"
    [ -f "$DL/fd/144m/x86BOOT.img" ] || m="$m freedos"
    { command -v ruff > /dev/null || [ -x "$TOOLS/ruff/ruff" ]; } || m="$m ruff"
    echo "$m"
}

if [ "${1:-}" = "check" ]; then
    echo "missing:$(missing)"
    [ -z "$(missing)" ]
    exit $?
fi

echo "=== ci deps ==="

# --- OpenWatcom v2 (16-bit DOS + Win32/VxD linker) ---------------------
if [ ! -x "$TOOLS/ow/binl/wcc" ]; then
    echo "  fetching OpenWatcom ($OW_VER)"
    mkdir -p "$TOOLS/ow" "$DL"
    if [ ! -f "$DL/ow-snapshot.tar.xz" ]; then
        curl -sSL -o "$DL/ow-snapshot.tar.xz" \
            "https://github.com/open-watcom/open-watcom-v2/releases/download/$OW_VER/ow-snapshot.tar.xz"
    fi
    tar -xJf "$DL/ow-snapshot.tar.xz" -C "$TOOLS/ow" --strip-components=1
else
    echo "  openwatcom: present"
fi

# --- FreeDOS 1.3 floppy edition (boot sector, KERNEL.SYS, COMMAND.COM, FDISK,
#     FORMAT, SYS) --------------------------------------------------------
if [ ! -f "$DL/fd/144m/x86BOOT.img" ]; then
    echo "  fetching FreeDOS 1.3 floppy edition"
    mkdir -p "$DL/fd"
    curl -sSL -o "$DL/FD13-FloppyEdition.zip" "$FREEDOS_URL"
    ( cd "$DL/fd" && unzip -oq "$DL/FD13-FloppyEdition.zip" )
else
    echo "  freedos: present"
fi

# --- ruff, the python linter: one static binary, no package needed --------
# Debian (trixie) has no ruff package, so it is fetched from the release the
# same way the toolchain is, into $TOOLS/ruff/ruff - which is exactly where
# tools/sast.sh looks for it after `command -v ruff`.
fetch_ruff() {
    if command -v ruff > /dev/null || [ -x "$TOOLS/ruff/ruff" ]; then
        echo "  ruff: present ($(command -v ruff || echo "$TOOLS/ruff/ruff"))"
        return 0
    fi
    echo "  fetching ruff ($RUFF_TRIPLE)"
    mkdir -p "$TOOLS/ruff" "$DL"
    curl -sSL -o "$DL/ruff.tar.gz" "$RUFF_URL"
    tar -xzf "$DL/ruff.tar.gz" -C "$TOOLS/ruff" --strip-components=1
    "$TOOLS/ruff/ruff" --version
}

# `tools/ci_deps.sh ruff` is the sast job: it wants the linter and nothing else
if [ "${1:-}" = "ruff" ]; then
    fetch_ruff
    echo "=== ci deps (ruff) done ==="
    exit 0
fi

# --- mtools, without root: unpack the .deb into a sysroot --------------
if ! command -v mcopy > /dev/null && [ ! -x "$TOOLS/sysroot/usr/bin/mcopy" ]; then
    echo "  fetching mtools (dpkg-deb -x into $TOOLS/sysroot)"
    mkdir -p "$DL/deb" "$TOOLS/sysroot"
    ( cd "$DL/deb" && apt-get download mtools > /dev/null 2>&1 || \
        curl -sSLO "$(apt-get --print-uris download mtools 2>/dev/null | awk '{print $1}' | tr -d "'" | head -1)" )
    for f in "$DL"/deb/mtools*.deb; do
        [ -f "$f" ] && dpkg-deb -x "$f" "$TOOLS/sysroot"
    done
else
    echo "  mtools: present"
fi

# --- the python linter (also fetched on its own by the sast job) ----------
fetch_ruff

echo "  missing now:$(missing)"
echo "=== ci deps done ==="

# The harness picks these up; export them from the CI job too.
echo "  hint: export PATH=$TOOLS/ow/binl:\$PATH INCLUDE=$TOOLS/ow/h"
echo "        export FD_BOOT=$DL/fd/144m/x86BOOT.img"
echo "        export MTOOLS_DIR=$TOOLS/sysroot/usr/bin"
echo "        export PATH=$TOOLS/ruff:\$PATH   # the python linter (tools/sast.sh)"
