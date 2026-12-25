#!/bin/bash
# run_win9x.sh - the Windows 9x side of the suite.
#
#    tests/run_win9x.sh                 # build + check the image (no VM needed)
#    tests/run_win9x.sh --deploy        # and, if the 9x VM is installed, install
#                                       # the miniport, reboot with a virtio-scsi
#                                       # disk and read the driver's COM1 log
#
# What each step is:
#
#   build   tools/build_win9x.sh scsi - the miniport, against the real DDK when
#           DDKROOT points at one, otherwise tests/win9x_check.sh links it
#           against the CI stubs (see that script: CI has no DDK).
#   check   tools/dumppe.py --check - the image really is what the 9x loader
#           needs (PE, subsystem native, exported DriverEntry, import names
#           undecorated and the module name SCSIPORT.SYS).  This is the check
#           that would have caught "linked as an LE VxD" and "entry point
#           decorated".
#   deploy  tests/win9x_deploy.py - mtools puts the .MPD in IOSUBSYS and the
#           registry values on the device node while the VM is stopped, then
#           the VM boots with a virtio-scsi disk and the driver has to say so
#           on COM1.  Skipped (with a note) when the install is not there yet.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
MPD="$BUILD/vscsi9x.mpd"
SDISK="$BUILD/scsi9x.img"
SERIAL="$BUILD/win9x-serial.log"
rc=0

echo "=== win9x suite ==="

echo "--- build"
if [ -f "${DDKROOT:-$HOME/ddk/win98ddk}/lib/scsiport.lib" ]; then
    bash "$ROOT/tools/build_win9x.sh" scsi || rc=1
else
    echo "  (no DDK at ${DDKROOT:-$HOME/ddk/win98ddk}: building the CI stub link)"
    DDKROOT=/nonexistent bash "$ROOT/tests/win9x_check.sh" || rc=1
fi

echo "--- check the image"
if [ -f "$MPD" ]; then
    python3 "$ROOT/tools/dumppe.py" --check "$MPD" || rc=1
elif [ -f "$BUILD/vscsi9x-stub.mpd" ]; then
    python3 "$ROOT/tools/dumppe.py" --check --allow-no-imports \
        "$BUILD/vscsi9x-stub.mpd" || rc=1
else
    echo "  ! no .mpd was built"; rc=1
fi

if [ "${1:-}" != "--deploy" ]; then
    echo "=== win9x suite: build+check $([ $rc = 0 ] && echo PASS || echo FAIL) ==="
    exit $rc
fi

echo "--- deploy into the installed VM"
if [ ! -f "$BUILD/win9x.img" ] || ! python3 "$ROOT/tests/win9x_deploy.py" --ls \
        WINDOWS/SYSTEM >/dev/null 2>&1; then
    echo "  (no installed 9x on $BUILD/win9x.img yet: run tests/win9x_install.py)"
    exit $rc
fi
python3 "$ROOT/tests/win9x_deploy.py" --geometry || {
    echo "  ! the volume's BPB geometry does not match the BIOS; the guest "
    echo "    would stop at 'Disk I/O error' - correct it with --fix-geometry"
    exit 1
}
if [ ! -f "$MPD" ]; then
    echo "  ! the deploy needs build/vscsi9x.mpd (build it with a real DDK)"; exit 1
fi

python3 "$ROOT/tests/win9x_deploy.py" --stop --shutdown-keys --wait 60
python3 "$ROOT/tests/win9x_deploy.py" --make-disk "$SDISK"
python3 "$ROOT/tests/win9x_deploy.py" --install "$MPD"
: > "$SERIAL"
python3 "$ROOT/tests/win9x_deploy.py" --start --virtio-scsi "$SDISK"

echo "--- waiting for the driver's COM1 log (up to 240s)"
deadline=$(( $(date +%s) + 240 ))
found=0
while [ "$(date +%s)" -lt "$deadline" ]; do
    if grep -a -q "VSCSI9X:" "$SERIAL" 2>/dev/null; then
        found=1
        break
    fi
    sleep 5
done
if [ $found = 1 ]; then
    grep -a "VSCSI9X:" "$SERIAL" | tail -5
    echo "=== win9x suite: deploy PASS ==="
else
    echo "  ! the miniport did not log on COM1; last lines:"
    tail -20 "$SERIAL"
    echo "=== win9x suite: deploy FAIL ==="
    rc=1
fi
exit $rc
