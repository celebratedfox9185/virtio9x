#!/bin/bash
# win9x_run.sh - run a 9x driver test without two VMs fighting over the image.
#
#    tests/win9x_run.sh gpu vga
#    tests/win9x_run.sh 9p 1
#
# Not a test of its own: it is the wrapper that makes one *possible* on a
# machine where other tests may have been interrupted.  Windows 98's image is a
# single file and QEMU takes a write lock on it, so a leftover VM from an
# earlier run makes the next `--start` fail to get the lock - while the deploy
# tool used to say nothing about it, and the test then read the previous boot's
# COM1 log and reported "the driver did nothing".  This clears the way, says
# what it killed, and only then runs the test (which refuses to start on its own
# if a QEMU is still up).
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
WHAT=${1:-gpu}
ARG=${2:-}

left=$(pgrep -f 'qemu-system-i38[6]' || true)
if [ -n "$left" ]; then
    echo "--- a QEMU is still running; stopping it first:"
    pgrep -af 'qemu-system-i38[6]' | sed 's/^/    /'
    pkill -f 'win9x[.]img' || true
    sleep 5
    pkill -9 -f 'win9x[.]img' 2>/dev/null || true
    sleep 2
fi
rm -f "$BUILD/win9x.pid"

case "$WHAT" in
gpu)   exec bash "$ROOT/tests/win9x_gpu.sh" "${ARG:-vga}" ;;
9p)    exec bash "$ROOT/tests/win9x_9p.sh" "${ARG:-1}" ;;
*)     echo "usage: $0 {gpu|9p} [argument]"; exit 2 ;;
esac
