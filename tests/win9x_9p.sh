#!/bin/bash
# win9x_9p.sh - the 9x virtio-9p VxD acceptance test: a host directory, read by
# Windows 98.
#
#    tests/win9x_9p.sh [SHAREDIR|1]
#
# The driver (win9x/9p/v9p9x.c) is the *DOS* host-directory code - the 9P2000.L
# client, the vfs layer and the FAT16 synthesis in dos/common/{v9p.c,vfs.c,
# vfat.c} - compiled a second time against the 9x transport, which is what
# win9x/inc/v9p32compat.h arranges (and what tools/build_win9x.sh 9p passes as
# -fi).  So this test is asking two things at once, on purpose:
#
#   * that the same source really runs in ring 0 on 98: the share mounts
#     (Tversion/Tattach), it lists two levels of subdirectory, it reads a file
#     by name, and the 9P messages the device answers come from the driver's
#     own page-locked block (a wrong physical address there means no reply at
#     all);
#   * that the *synthesised volume* is still a volume: the boot record, the FAT
#     chains, the root directory with its VFAT long name and a file's data are
#     read back sector by sector and checked against the host's copy.
#
# The share is the one the DOS suite uses (tests/run_all.sh vfat/9pfat builds
# the same tree), so the numbers in the two guests' logs are comparable - and
# the line the test greps for, V9PATRESULT, is the DOS tool's own line
# (dos/tools/vfattest.c).
#
# One thing about the expectations, learned from a run: the *order* of the
# entries in the listing comes from the host filesystem's readdir, not from the
# order the share was built in, so nothing here may depend on an entry's index
# ("entry 0 hello.txt" is wrong twice a day and right the rest of the time).
#
# What a PASS does *not* mean: that 98 shows the share as a drive letter.  That
# needs 9x's storage stack to bind a device to the volume, which is the wall
# docs/dos-9p.md §8 and docs/win9x-plan.md describe (this machine enumerates no
# PCI function, so CONFIGMG never starts one).  This test proves the layer
# underneath it.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
DEPLOY="python3 $ROOT/tests/win9x_deploy.py"
VXD="$BUILD/v9p9x.vxd"
SHARE=${1:-1}
WAIT_BOOT=${WAIT_BOOT:-150}
WAIT_RESULT=${WAIT_RESULT:-120}

[ -f "$VXD" ] || {
    echo "! $VXD is missing - build it first: tools/build_win9x.sh 9p"
    exit 1
}

# One 9x test at a time: two share the machine image and the QMP socket, and
# the second QEMU then fails to get the write lock while the deploy tool says
# nothing - which reads as "the driver did nothing".
if pgrep -f 'qemu-system-i38[6]' > /dev/null; then
    echo "! a QEMU is already running (another test?): stop it first"
    pgrep -af 'qemu-system-i38[6]'
    exit 1
fi

stop_guest() {
    local pid n
    pid=$(cat "$BUILD/win9x.pid" 2>/dev/null || true)
    [ -n "$pid" ] || return 0
    # three tries at the guest's own shutdown, then a hard kill below: the loop
    # counter is deliberately unnamed (`_`) - nothing in the body uses it
    for _ in 1 2 3; do
        $DEPLOY --keys esc --keys esc --keys ctrl+esc --keys u --keys ret \
            --keys ret > /dev/null
        n=0
        while [ $n -lt 12 ]; do
            sleep 3
            n=$((n + 1))
            [ -d "/proc/$pid" ] || { sleep 3; return 0; }
        done
    done
    $DEPLOY --stop --wait 10 > /dev/null 2>&1 || true
    # The next boot cannot start while this one still holds the disk image
    # (QEMU: "Failed to get write lock"), and the deploy tool says nothing
    # about it - the test would then read the *previous* boot's COM1 log.  So
    # the guest is confirmed gone, and a wedged one is killed.
    n=0
    while [ -d "/proc/$pid" ] && [ $n -lt 20 ]; do
        sleep 1
        n=$((n + 1))
    done
    if [ -d "/proc/$pid" ]; then
        echo "  (the guest would not shut down: killing pid $pid)"
        kill -9 "$pid" 2>/dev/null
        sleep 3
    fi
}

# the share: the same files the DOS suite shares, unless one was named
case "$SHARE" in
1)  $DEPLOY --virtio-9p-mkdir > /dev/null ;;
esac

echo "=== 9x virtio-9p VxD test: V9P9X.VXD (share: $SHARE) ==="
echo "--- restore the base image"
python3 "$ROOT/tests/win9x_install.py" --restore-base || exit 1

echo "--- deploy the VxD and register it the way 98 loads static VxDs"
$DEPLOY --boot-log on || exit 1
$DEPLOY --vxd-deploy V9P9X:V9P9X.VXD --vxd-deploy-file "$VXD" || exit 1

echo "--- boot 1: import the registry (StartUp .BAT)"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start > /dev/null || exit 1
sleep "$WAIT_BOOT"
stop_guest

echo "--- boot 2: the VxD loads at boot, with the host directory shared"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start --virtio-9p "$SHARE" > /dev/null || exit 1

n=0
while [ $n -lt "$WAIT_RESULT" ]; do
    grep -aq "V9PATRESULT" "$BUILD/win9x-serial.log" 2>/dev/null && break
    sleep 3
    n=$((n + 3))
done

echo "--- the driver's bring-up and the client's own lines:"
tr -d '\r' < "$BUILD/win9x-serial.log" | grep -a -E 'V9P9X|V9P:|vfs:|vfat:' | head -60

echo "--- what the test looks for:"
ok=1
for pat in "V9P9X: SYS_DEVICE_INIT" \
           "V9P: Rversion msize" \
           "V9P9X: backend 9P2000.L" \
           "hello.txt file 30 bytes" \
           "V9P9X: volume 16405 sectors" \
           "V9P9X: boot bytes/sector 512 sectors/cluster 4 reserved 1 FATs 2" \
           "V9P9X: root: LFN \"hello.txt\" as HELLO.TXT type 20 size 30 clu" \
           "V9P9X: file hello.txt (30 bytes): hello from the host 9p share" \
           "V9PATRESULT mount=1 build=1 bpb=1 fat=1 dir=1 data=1 lfn=1" \
           "V9P9X: result ok=1"; do
    if grep -aq -- "$pat" "$BUILD/win9x-serial.log"; then
        echo "  ok      $pat"
    else
        echo "  MISSING $pat"
        ok=0
    fi
done

stop_guest

echo
if [ "$ok" = 1 ]; then
    echo "=== PASS: Windows 98 mounted the host directory and read the volume ==="
    exit 0
fi
echo "=== FAIL: the driver did not get all the way through ==="
exit 1
