#!/bin/bash
# win9x_console.sh - the 9x virtio-console VxD acceptance test, end to end.
#
#    tests/win9x_console.sh
#
# What it checks, and why both directions are separate checks:
#
#   greeting      the VxD writes "VSCON9X: driver ready" when it comes up, so
#                 seeing it on the host side of the console proves the guest
#                 found the device, built both queues and can *send*;
#   PING/PONG     the rig pushes a line in, the VxD polls the receive queue from
#                 a VMM time-out and answers "VSCON9X: PONG", so the answer
#                 proves the host -> guest direction and the polling work.
#
# The driver is a *static* VxD: it is loaded by naming it in SYSTEM.INI's
# [386Enh], which needs no registry and no INF - the one 9x driver in this pack
# that a file copy installs.
#
# The same test is the one that shows whether the VxD foundation works at all
# (DDB_Control_Proc being a VxD procedure and not a C function, see
# win9x/common/vxdctl.asm): the first line of the log is the driver saying it
# was called.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
DEPLOY="python3 $ROOT/tests/win9x_deploy.py"
VXD="$BUILD/vscon9x.vxd"
SOCK="$BUILD/vcon.sock"
WAIT_BOOT=${WAIT_BOOT:-140}
WAIT_GREET=${WAIT_GREET:-40}

[ -f "$VXD" ] || {
    echo "! $VXD is missing - build it first: tools/build_win9x.sh serial"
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

echo "=== 9x virtio-console VxD test: VSCON9X.VXD ==="
echo "--- restore the base image (the machine is disposable)"
python3 "$ROOT/tests/win9x_install.py" --restore-base || exit 1

echo "--- deploy the VxD and name it in SYSTEM.INI"
$DEPLOY --inject "$VXD:WINDOWS/SYSTEM/VSCON9X.VXD" || exit 1
$DEPLOY --system-ini-device VSCON9X.VXD || exit 1
$DEPLOY --geometry || exit 1

echo "--- boot with a virtio-console on a host socket"
: > "$BUILD/win9x-serial.log"
rm -f "$SOCK"
$DEPLOY --start --virtio-console "$SOCK" > /dev/null || exit 1

ok_greet=0
# the host side of the console: wait for the greeting the guest sends
for _ in $(seq 1 $((WAIT_GREET / 5))); do
    sleep 5
    if [ -S "$SOCK" ] && \
       python3 "$ROOT/tests/vcon_peer.py" --sock "$SOCK" --greet 5 \
           --greet-text "driver ready" > "$BUILD/vcon-greet.log" 2>&1; then
        ok_greet=1
        break
    fi
    grep -aq "VSCON9X" "$BUILD/win9x-serial.log" 2>/dev/null && break
done
echo "--- host side of the console:"
cat "$BUILD/vcon-greet.log" 2>/dev/null | head -10

ok_ping=0
if [ "$ok_greet" = 1 ]; then
    echo "--- pushing a line into the guest (PING -> PONG)"
    if python3 "$ROOT/tests/vcon_peer.py" --sock "$SOCK" --send PING \
            --expect PONG --timeout 60 > "$BUILD/vcon-ping.log" 2>&1; then
        ok_ping=1
    fi
    cat "$BUILD/vcon-ping.log" | head -10
else
    echo "--- no greeting: not asking for PONG"
fi

stop_guest

echo "--- what the driver said on COM1"
tr -d '\r' < "$BUILD/win9x-serial.log" | sed -n '/VSCON9X/,$p' | head -25

echo
if [ "$ok_greet" = 1 ] && [ "$ok_ping" = 1 ]; then
    echo "=== PASS: both directions ==="
elif [ "$ok_greet" = 1 ]; then
    echo "=== PARTIAL: guest -> host works, host -> guest did not answer ==="
    exit 1
else
    echo "=== FAIL: nothing came back from the guest ==="
    exit 1
fi
exit 0
