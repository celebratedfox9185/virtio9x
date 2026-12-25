#!/bin/bash
# win9x_net.sh - the 9x NDIS 4.0 miniport acceptance test, end to end.
#
#    tests/win9x_net.sh
#
# What it does, and why in this order:
#
#   restore     the installed 98 SE image (images/win98se-base.img.xz) is
#               unpacked, because every run has to start from the same
#               machine and a 9x install takes the better part of an hour;
#   deploy      build/vnet9x.sys goes into WINDOWS\SYSTEM, its Net class
#               device node and the Enum entry are written as a .REG, and a
#               .BAT in the StartUp folder imports it on the next boot;
#   boot 1      the guest imports the registry (the .BAT writes its COM1
#               lines, which is how we know the import happened at all);
#   boot 2      NDIS.VXD reads DevLoader=*ndis / DeviceVxDs=VNET9X.SYS and
#               loads the driver - which is its first chance to say
#               "VNET9X: ..." on COM1.  That line is the test.
#
# The card is attached with --virtio-net (QEMU's user-mode network, 10.0.2.x),
# so a driver that comes up far enough to send will also see an answer: the
# log prints the MAC and the link state the device reports.
#
# Like the storage miniport's test, the guest is shut down from the keyboard
# rather than killed: a running 9x caches registry writes and its FAT, so a
# hard kill leaves a disk that the next run cannot trust.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
DEPLOY="python3 $ROOT/tests/win9x_deploy.py"
SYS="$BUILD/vnet9x.sys"
WAIT_BOOT=${WAIT_BOOT:-140}          # seconds for a boot to reach the desktop
WAIT_DRIVER=${WAIT_DRIVER:-240}      # seconds to watch COM1 for the driver
                                     # (a 98 SE boot under TCG takes ~2.5 min, and
                                     # two VMs at once take longer still)

[ -f "$SYS" ] || {
    echo "! $SYS is missing - build it first:"
    echo "    tools/build_win9x.sh net"
    exit 1
}

stop_guest() {
    local pid attempt n
    pid=$(cat "$BUILD/win9x.pid" 2>/dev/null || true)
    [ -n "$pid" ] || return 0
    for attempt in 1 2 3; do
        $DEPLOY --keys esc --keys esc --keys ctrl+esc --keys u --keys ret \
            --keys ret > /dev/null
        n=0
        while [ $n -lt 12 ]; do
            sleep 3
            n=$((n + 1))
            [ -d "/proc/$pid" ] || { sleep 3; return 0; }
        done
        echo "  (shutdown attempt $attempt did not take; retrying)"
    done
    echo "  ! the guest did not shut down; forcing"
    $DEPLOY --stop --wait 10 > /dev/null 2>&1 || true
    sleep 2
}

echo "=== 9x NDIS miniport test: VNET9X.SYS ==="
echo "--- restore the base image (the machine is disposable)"
python3 "$ROOT/tests/win9x_install.py" --restore-base || exit 1

echo "--- deploy the driver, its Net class node and the Enum entry"
$DEPLOY --install-net "$SYS" || exit 1
$DEPLOY --geometry || exit 1

echo "--- boot 1: the guest imports the registry (StartUp .BAT)"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start --virtio-net > /dev/null || exit 1
sleep "$WAIT_BOOT"
stop_guest

echo "--- what the guest registry says after the import"
$DEPLOY --hive-check "after boot 1" || true

echo "--- boot 2: NDIS.VXD should load the miniport now"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start --virtio-net > /dev/null || exit 1

ok=0
for _ in $(seq 1 $((WAIT_DRIVER / 5))); do
    sleep 5
    if grep -aq "VNET9X" "$BUILD/win9x-serial.log" 2>/dev/null; then
        ok=1
        break
    fi
done

stop_guest
echo "--- what the guest registry says after boot 2"
$DEPLOY --hive-check "after boot 2" || true

echo
if [ "$ok" = 1 ]; then
    echo "=== the driver ran: what it said ==="
    tr -d '\r' < "$BUILD/win9x-serial.log" | sed -n '/VNET9X/,$p' | head -30
    echo "=== PASS ==="
else
    echo "=== the driver said nothing on COM1 ==="
    tr -d '\r' < "$BUILD/win9x-serial.log" | tail -10
    echo "=== FAIL ==="
fi
exit $((1 - ok))
