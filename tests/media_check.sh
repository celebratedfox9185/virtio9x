#!/bin/bash
# media_check.sh - the release media *boot*, which is the only thing about a
# boot image that can be measured.
#
#   tests/media_check.sh [release-dir]     # default: build/release
#
# The floppy and the CD are built by tools/mkmedia.py and packed by
# tools/make_release.sh.  Everything about them can look right - a valid
# FAT12 BPB, a valid ISO-9660 volume, an El Torito catalog that an ISO reader
# dereferences without complaint - and the machine still not boot, which is
# exactly what happened three times while this was written (STATUS.md round 8:
# the boot system identifier one byte early, the catalog pointer one byte late,
# the boot image's load RBA four times too far into the disc; none of the three
# is visible to an ISO reader).
#
# So this boots them: the DOS floppy with `-fda`, the DOS CD with `-cdrom`, a
# headless QEMU and COM1 to a file.  The floppy's AUTOEXEC.BAT writes
# V9X-MEDIA-BOOT-OK to COM1 - after FDCONFIG.SYS has loaded the drivers - so a
# run that reaches that line is a boot that got all the way through them.
#
# Needs qemu-system-i386.  TIMEOUT (seconds per boot, default 90).
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
REL=${1:-$ROOT/build/release}
QEMU=${QEMU:-qemu-system-i386}
TIMEOUT=${TIMEOUT:-90}
MARKER=${MARKER:-V9X-MEDIA-BOOT-OK}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

if [ ! -d "$REL" ]; then
    echo "media_check: no $REL (run tools/make_release.sh first)"
    exit 1
fi

pass=0
fail=0
skip=0

# boot <what> <qemu args...>
boot() {
    local what="$1"; shift
    local log="$TMP/$what.log"
    : > "$log"

    # a timeout of its own: QEMU is told to quit, and if the guest is wedged
    # the timeout takes the process instead
    timeout "$TIMEOUT" "$QEMU" -M pc -m 64 -display none -no-reboot \
            -serial "file:$log" "$@" > /dev/null 2>&1

    if grep -aq "$MARKER" "$log"; then
        echo "  PASS   $what (reached $MARKER)"
        pass=$((pass + 1))
    else
        echo "  FAIL   $what (no $MARKER on COM1)"
        tr -d '\r' < "$log" | tail -15 | sed 's/^/  | /'
        fail=$((fail + 1))
    fi
}

echo "=== release media ($REL) ==="

for img in "$REL"/virtio9x-dos-*.img; do
    [ -f "$img" ] || { echo "  skip   no DOS floppy image"; skip=$((skip + 1)); continue; }
    boot "floppy $(basename "$img")" -fda "$img" -boot a
done

for iso in "$REL"/virtio9x-dos-*.iso; do
    [ -f "$iso" ] || { echo "  skip   no DOS CD image"; skip=$((skip + 1)); continue; }
    boot "cd     $(basename "$iso")" -cdrom "$iso" -boot d
done

echo "=== media_check: $pass passed, $fail failed, $skip skipped ==="
[ "$fail" = 0 ] || exit 1
exit 0
