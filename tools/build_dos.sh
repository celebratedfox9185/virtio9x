#!/bin/bash
# build_dos.sh - build everything for the DOS (16-bit real mode) side.
#
#   tools/build_dos.sh            # build the probe tool and the drivers
#   tools/build_dos.sh probe      # only the probe
#
# Needs OpenWatcom (WATCOM env var or ~/tools/ow) and nasm.  No C run-time
# library is linked into the drivers: they define their own entry points.
set -e

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
WATCOM=${WATCOM:-$HOME/tools/ow}
export WATCOM
export PATH="$WATCOM/binl:$PATH"
export INCLUDE="$WATCOM/h"

CC="wcc -ms -bt=dos -3 -zq -I$ROOT/dos/inc -I$ROOT/dos/inc"
CFLAGS="-os -w3"

mkdir -p "$BUILD"

what=${1:-all}

sources_common="util pci16 vq vdev vblk vscsi vrng"

build_common() {
    for f in $sources_common; do
        echo "  CC   dos/common/$f.c"
        $CC $CFLAGS -fo="$BUILD/$f.obj" "$ROOT/dos/common/$f.c"
    done
    echo "  ASM  dos/common/asm16.asm"
    nasm -f obj -o "$BUILD/asm16.obj" "$ROOT/dos/common/asm16.asm"
    # the staging area lives in vblk.c
    echo "  OBJ  dos/common/vblk.c (staging area)"
}

build_probe() {
    echo "  CC   dos/tools/vprobe.c"
    $CC $CFLAGS -fo="$BUILD/vprobe.obj" "$ROOT/dos/tools/vprobe.c"
    echo "  LINK probe.exe"
    wlink system dos \
        name "$BUILD/vprobe.exe" \
        option map="$BUILD/vprobe.map" \
        file "$BUILD/vprobe.obj" \
        file "$BUILD/util.obj" \
        file "$BUILD/pci16.obj" \
        file "$BUILD/vq.obj" \
        file "$BUILD/vdev.obj" \
        file "$BUILD/vblk.obj" \
        file "$BUILD/vscsi.obj" \
        file "$BUILD/vrng.obj" \
        file "$BUILD/asm16.obj" \
        > "$BUILD/vprobe.link.log" 2>&1 || { cat "$BUILD/vprobe.link.log"; return 1; }
    ls -l "$BUILD/vprobe.exe"
}

echo "=== virtio9x DOS build (watcom $WATCOM) ==="
case "$what" in
probe)
    build_common
    build_probe
    ;;
all)
    build_common
    build_probe
    ;;
*)
    echo "usage: $0 [all|probe]"; exit 2;;
esac
echo "=== done ==="
