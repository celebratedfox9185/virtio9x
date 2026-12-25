#!/bin/bash
# win9x_gpu.sh - the 9x virtio-gpu VxD acceptance test, and the 9x half of the
# two-sided display proof the DOS test (tests/run_all.sh gpu) already makes.
#
#    tests/win9x_gpu.sh [vga|pci|gl-vga|gl-pci]
#
# What is being proved: that a Windows 98 guest's *pixels* reach the host's
# display through virtio-gpu - not that a driver loaded.  The driver
# (win9x/gpu/vgpu9x.c) brings the modern transport up, finds a pixel format the
# device accepts, allocates a page-locked contiguous block for a framebuffer,
# attaches it to a 2D resource, puts that resource on scanout 0 and draws eight
# colour bars into it.  For each bar it prints a claim about the *display*:
#
#     GPUBAR 1 160,120 255 0 0
#
# and the rig takes a QMP screendump.  tests/gpu_pixels.py compares the two, so
# a PASS says the host really shows what the guest drew - the same checker the
# DOS test uses, because the guest's claim is the only thing a headless test can
# take from the inside and the screenshot is the only thing it can take from the
# outside.  A picture that never left the guest cannot pass this.
#
# Why `vga` (virtio-vga) is the interesting device: it is the same control
# queue plus a VGA compatibility window and a video BIOS, so the machine has a
# console for 98's own VGA driver and our resource is a *second* thing that can
# own the scanout.  That is the real situation on 9x - 9x's display driver keeps
# setting modes - and it is why the VxD re-issues SET_SCANOUT from a VMM
# time-out (five minutes' worth) instead of once at bring-up.  With `-vga none`
# there is no second console, so the screenshot is exactly what our driver put
# on scanout 0.
#
# `gl-vga`/`gl-pci` are the 3D-capable functions (virtio-vga-gl /
# virtio-gpu-gl-pci).  They need a host with a GL implementation behind
# egl-headless; where there is none the rig says so instead of pretending, and
# with one the difference shows up in the driver's log as non-zero capsets.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
DEPLOY="python3 $ROOT/tests/win9x_deploy.py"
VXD="$BUILD/vgpu9x.vxd"
WHO=${1:-vga}
WAIT_BOOT=${WAIT_BOOT:-150}
WAIT_PRESENT=${WAIT_PRESENT:-90}

[ -f "$VXD" ] || {
    echo "! $VXD is missing - build it first: tools/build_win9x.sh gpu"
    exit 1
}

# One 9x test at a time, and it says so: two tests share the machine image and
# the QMP socket, and the second QEMU then fails to get the write lock while
# the deploy tool reports success - which looks like "the driver did nothing".
if pgrep -f 'qemu-system-i38[6]' > /dev/null; then
    echo "! a QEMU is already running (another test?): stop it first"
    pgrep -af 'qemu-system-i38[6]'
    exit 1
fi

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
    done
    $DEPLOY --stop --wait 10 > /dev/null 2>&1 || true
    # The next boot cannot start while this one still holds the disk image:
    # QEMU refuses with "Failed to get write lock", the deploy says nothing,
    # and the test then reads the *previous* boot's COM1 log.  So the guest is
    # confirmed gone before anything else happens - a 9x that is wedged in a
    # modal dialog is a hard kill, which is what a test rig is for.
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

echo "=== 9x virtio-gpu VxD test: VGPU9X.VXD ($WHO) ==="
echo "--- restore the base image"
python3 "$ROOT/tests/win9x_install.py" --restore-base || exit 1

echo "--- deploy the VxD and register it the way 98 loads static VxDs"
$DEPLOY --boot-log on || exit 1
$DEPLOY --vxd-deploy VGPU9X:VGPU9X.VXD --vxd-deploy-file "$VXD" || exit 1

echo "--- boot 1: import the registry (StartUp .BAT)"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start > /dev/null || exit 1
sleep "$WAIT_BOOT"
stop_guest

echo "--- boot 2: the VxD loads at boot, with virtio-gpu ($WHO)"
: > "$BUILD/win9x-serial.log"
$DEPLOY --start --virtio-gpu "$WHO" > /dev/null || exit 1

# The VxD takes the scanout during VMM's device init, long before the desktop
# and long before 9x's own VGA driver has had its say.  So this waits for the
# driver's own bring-up to have printed what it drew, and only then takes the
# picture: the re-present loop is running by then, and the shot has to catch it
# (the checker is what decides, not the order).
n=0
while [ $n -lt "$WAIT_PRESENT" ]; do
    if grep -aq "GPUBAR 7" "$BUILD/win9x-serial.log" 2>/dev/null; then
        break
    fi
    sleep 3
    n=$((n + 3))
done

echo "--- the driver's bring-up:"
tr -d '\r' < "$BUILD/win9x-serial.log" | grep -a "VGPU9X" | head -24

if ! grep -aq "GPUBAR 7" "$BUILD/win9x-serial.log" 2>/dev/null; then
    echo "--- the driver did not get as far as drawing; log tail:"
    tr -d '\r' < "$BUILD/win9x-serial.log" | tail -10
    stop_guest
    echo "=== FAIL: nothing from the driver ==="
    exit 1
fi

# A shot a little after the draw (the re-present has happened at least once),
# and the checker decides.  Three attempts, because the window is 2 s wide and
# the first shot can land in the middle of 9x's own mode set.
ok=0
for attempt in 1 2 3; do
    sleep 4
    $DEPLOY --shot "$BUILD/gpu9x.png" > /dev/null || continue
    if python3 "$ROOT/tests/gpu_pixels.py" "$BUILD/gpu9x.png" \
            "$BUILD/win9x-serial.log" > "$BUILD/ci-gpu9x.pixels" 2>&1; then
        ok=1
        break
    fi
    echo "--- attempt $attempt:"
    sed 's/^/  | /' "$BUILD/ci-gpu9x.pixels"
done

echo "--- the host's screenshot against the guest's claims:"
sed 's/^/  | /' "$BUILD/ci-gpu9x.pixels" 2>/dev/null | head -14

echo "--- the re-present loop (the driver's own timer):"
tr -d '\r' < "$BUILD/win9x-serial.log" | grep -a "VGPU9X: present" | tail -4

stop_guest

echo
if [ "$ok" = 1 ]; then
    echo "=== PASS: the host shows the bars the 98 guest drew ==="
    exit 0
fi
echo "=== FAIL: the guest drew the bars, the host does not show them ==="
exit 1
