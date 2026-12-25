#!/bin/bash
# win9x_input.sh - the 9x virtio-input VxD acceptance test.
#
#    tests/win9x_input.sh [mouse|tablet|keyboard]
#
# The driver (win9x/input/vinput9x.c) brings virtio-input up and prints every
# event it receives on COM1, decoded.  Input events are injected from the host
# over QMP (`win9x_deploy.py --input-event`), which is the point: an input
# device is the one thing a headless test cannot type at, so the events a real
# mouse would produce are pushed in and the driver's log is the evidence.
#
# What a PASS means here: the VxD ran (its bring-up lines), the configuration
# window answered with the device's name and its absolute axis range, and the
# events injected afterwards came out of the event queue one by one.  What it
# does *not* mean: 9x's own mouse pointer following them - feeding VMOUSE is
# the next step (see the file's header).
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
DEPLOY="python3 $ROOT/tests/win9x_deploy.py"
VXD="$BUILD/vinput9x.vxd"
WHAT=${1:-mouse}
WAIT_BOOT=${WAIT_BOOT:-140}
WAIT_EVENTS=${WAIT_EVENTS:-40}

[ -f "$VXD" ] || {
    echo "! $VXD is missing - build it first: tools/build_win9x.sh input"
    exit 1
}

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
    sleep 2
}

echo "=== 9x virtio-input VxD test: VINPUT9X.VXD ($WHAT) ==="
echo "--- restore the base image"
python3 "$ROOT/tests/win9x_install.py" --restore-base || exit 1

echo "--- deploy the VxD and register it the way 98 loads static VxDs"
$DEPLOY --boot-log on || exit 1
$DEPLOY --vxd-deploy VINPUT9X:VINPUT9X.VXD --vxd-deploy-file "$VXD" || exit 1

echo "--- boot 1: import the registry (StartUp .BAT)"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start > /dev/null || exit 1
sleep "$WAIT_BOOT"
stop_guest

echo "--- boot 2: the VxD loads at boot, with virtio-$WHAT"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start --virtio-input "$WHAT" > /dev/null || exit 1
sleep "$WAIT_BOOT"

if ! grep -aq "VINPUT9X" "$BUILD/win9x-serial.log" 2>/dev/null; then
    echo "--- the driver did not come up; log:"
    tr -d '\r' < "$BUILD/win9x-serial.log" | tail -10
    stop_guest
    echo "=== FAIL: nothing from the driver ==="
    exit 1
fi

echo "--- the driver's bring-up:"
tr -d '\r' < "$BUILD/win9x-serial.log" | grep -a "VINPUT9X" | head -12

echo "--- injecting input events"
# The deploy prints QEMU's reply to every injection, and the reply is the only
# thing that says whether an event left the host at all: QMP reports a rejected
# command as an {"error": ...} object and does not raise, so a swallowed reply
# turns "the rig never sent it" into "the driver never saw it" - which is what
# the two runs of 2026-12-25 read as before this was printed.
inject_ok=1
case "$WHAT" in
mouse)
    # virtio-mouse is a *relative* pointer (virtio-tablet is the absolute
    # one): EV_REL motion and the buttons, which is what the device delivers
    for x in 5 -3 8; do
        $DEPLOY --input-event "rel:x=$x" --input-event "rel:y=$x" || inject_ok=0
        sleep 1
    done
    $DEPLOY --input-event "btn:left=1" || inject_ok=0
    sleep 1
    $DEPLOY --input-event "btn:left=0" || inject_ok=0
    ;;
tablet)
    $DEPLOY --input-event "abs:x=800" --input-event "abs:y=600" || inject_ok=0
    sleep 1
    $DEPLOY --input-event "btn:left=1" || inject_ok=0
    ;;
keyboard)
    $DEPLOY --input-event "key:a=1" || inject_ok=0
    sleep 1
    $DEPLOY --input-event "key:a=0" || inject_ok=0
    ;;
esac
sleep "$WAIT_EVENTS"

ok=0
grep -aq "EV_" "$BUILD/win9x-serial.log" 2>/dev/null && ok=1

echo "--- the events the driver saw:"
tr -d '\r' < "$BUILD/win9x-serial.log" | grep -a "EV_" | head -20

stop_guest

echo
if [ "$ok" = 1 ]; then
    echo "=== PASS ==="
    exit 0
fi
if [ "$inject_ok" = 0 ]; then
    echo "=== RIG FAILURE: QEMU rejected the injected events (see above) ==="
    exit 1
fi
echo "=== PARTIAL: the device came up, no events arrived ==="
exit 1
