#!/bin/bash
# win9x_miniport.sh - the 9x storage miniport acceptance test, end to end.
#
#    tests/win9x_miniport.sh                # virtio-scsi (vscsi9x.mpd)
#    tests/win9x_miniport.sh blk            # virtio-blk (vblk9x.mpd)
#
# Installing a 9x storage driver takes two boots, because the registration only
# exists after the guest has imported it:
#
#   boot 1   a Startup .BAT runs `REGEDIT /S V9XDEP.REG`, which writes the
#            device node (Services\Class\SCSI\0000 with MatchingDeviceId,
#            DevLoader=*IOS and PortDriver=<the .MPD>) into the hive;
#   boot 2   CONFIGMG binds the PCI function to that node, creates the Enum
#            entry, and IOS loads the port driver - which is the driver's first
#            chance to say anything on COM1.
#
# The controller is attached at start-up (a virtio *disk* must not be: SeaBIOS
# hangs trying to boot it - see docs/win9x-plans.md), and the guest is shut
# down from the keyboard instead of being killed, because a hard kill leaves
# the FAT unreadable.  Every step prints what it is doing; the last thing it
# prints is what the driver said.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
DEPLOY="python3 $ROOT/tests/win9x_deploy.py"
MPD="$BUILD/vscsi9x.mpd"
NAME="VSCSI9X.MPD"
WAIT_BOOT=${WAIT_BOOT:-140}         # seconds for a boot to reach the desktop
WAIT_DRIVER=${WAIT_DRIVER:-120}      # seconds to watch COM1 for the driver
DEV="-device virtio-scsi-pci,id=vs0"

if [ "${1:-}" = "blk" ]; then
    MPD="$BUILD/vblk9x.mpd"
    NAME="VBLK9X.MPD"
    DEV="-device virtio-blk-pci,id=vb0"
fi

[ -f "$MPD" ] || { echo "! $MPD is missing - build it first"; exit 1; }

# Shut the guest down from the keyboard, with retries: the keys land on
# whatever window has focus, and a missed pass would leave the VM running (and
# the registry write unflushed).  A forced stop is the last resort and usually
# leaves the FAT unreadable, so the hive checks below want this to succeed.
stop_guest() {
    local pid
    pid=$(cat "$BUILD/win9x.pid" 2>/dev/null || true)
    [ -n "$pid" ] || return 0
    for attempt in 1 2 3; do
        $DEPLOY --keys esc --keys esc --keys ctrl+esc --keys u --keys ret > /dev/null
        local n=0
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

echo "=== 9x miniport test: $NAME ==="
echo "--- restore the base image (the machine is disposable)"
python3 "$ROOT/tests/win9x_install.py" --restore-base || exit 1

echo "--- deploy $NAME and its registry node"
$DEPLOY --inject "$MPD:WINDOWS/SYSTEM/IOSUBSYS/$NAME" || exit 1
$DEPLOY --install "$MPD" || exit 1
$DEPLOY --geometry || exit 1

echo "--- boot 1: the guest imports the registry (Startup .BAT)"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start --extra "$DEV" > /dev/null || exit 1
sleep "$WAIT_BOOT"

stop_guest

echo "--- what the guest registry says after the import"
$DEPLOY --hive-check "after boot 1" || true

echo "--- boot 2: IOS should load the port driver now"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start --extra "$DEV" > /dev/null || exit 1

ok=0
for _ in $(seq 1 $((WAIT_DRIVER / 5))); do
    sleep 5
    if grep -aq "miniport for Windows 9x" "$BUILD/win9x-serial.log" 2>/dev/null; then
        ok=1
        break
    fi
done

# stop first (a running 9x can leave the FAT mid-flight), then read the hive:
# the question this answers is whether the Enum entry survived the boot or was
# discarded, and whether anything got bound
stop_guest
echo "--- what the guest registry says after boot 2"
$DEPLOY --hive-check "after boot 2" || true

echo
if [ "$ok" = 1 ]; then
    echo "=== the driver ran: what it said ==="
    tr -d '\r' < "$BUILD/win9x-serial.log" | head -30
    echo "=== PASS ==="
else
    echo "=== the driver said nothing on COM1 ==="
    tr -d '\r' < "$BUILD/win9x-serial.log" | head -10
    echo "=== FAIL ==="
fi
exit $((1 - ok))
