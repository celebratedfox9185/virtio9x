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

CC="wcc -ms -bt=dos -3 -zq -I$ROOT/dos/inc"
CFLAGS="-os -w3 -s"
# the resident drivers link no C run-time library at all: -zl keeps the
# default-library records out of the objects
CFLAGS_DRV="$CFLAGS -zl"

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
}

# the resident objects: no C library, everything in one flat image
build_resident_objs() {
    for f in util pci16 vq vdev vblk vscsi vrng; do
        echo "  CC   (i13test)
    build_resident_objs
    build_i13test
    ;;
drv) dos/common/$f.c"
        $CC $CFLAGS_DRV -DVQ_ARENA_BYTES=${VQ_ARENA_BYTES:-36864} -fo="$BUILD/d_$f.obj" "$ROOT/dos/common/$f.c"
    done
    echo "  ASM  (i13test)
    build_resident_objs
    build_i13test
    ;;
drv) dos/common/asm16.asm"
    nasm -f obj -o "$BUILD/d_asm16.obj" "$ROOT/dos/common/asm16.asm"
}

# A DOS device driver (.SYS): one flat image whose first bytes are the
# device header, with the whole driver inside a single 64K segment - which
# is what DOS loads a driver into.
build_driver() {
    echo "  CC   (i13test)
    build_resident_objs
    build_i13test
    ;;
drv) dos/blk/vblk_drv.c"
    $CC $CFLAGS_DRV -DVQ_ARENA_BYTES=${VQ_ARENA_BYTES:-36864} -fo="$BUILD/d_vblk_drv.obj" "$ROOT/dos/blk/vblk_drv.c"
    echo "  ASM  (i13test)
    build_resident_objs
    build_i13test
    ;;
drv) dos/common/drvhdr.asm"
    nasm -f obj -o "$BUILD/d_drvhdr.obj" "$ROOT/dos/common/drvhdr.asm"
    echo "  LINK vblk.sys"
    arena=${VQ_ARENA_BYTES:-36864}
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/vblk.sys" \
        option map="$BUILD/vblk.map", nodefaultlibs \
        file "$BUILD/d_drvhdr.obj" \
        file "$BUILD/d_asm16.obj" \
        file "$BUILD/d_util.obj" \
        file "$BUILD/d_pci16.obj" \
        file "$BUILD/d_vq.obj" \
        file "$BUILD/d_vdev.obj" \
        file "$BUILD/d_vblk.obj" \
        file "$BUILD/d_vscsi.obj" \
        file "$BUILD/d_vrng.obj" \
        file "$BUILD/d_vblk_drv.obj" \
        > "$BUILD/vblk.link.log" 2>&1 || { cat "$BUILD/vblk.link.log"; return 1; }
    ls -l "$BUILD/vblk.sys"
}

build_tools() {
    echo "  CC   dos/tools/vdir.c"
    $CC $CFLAGS -fo="$BUILD/vdir.obj" "$ROOT/dos/tools/vdir.c"
    echo "  CC   dos/tools/serout.c"
    $CC $CFLAGS -fo="$BUILD/serout.obj" "$ROOT/dos/tools/serout.c"
    echo "  LINK serout.exe"
    wlink system dos name "$BUILD/serout.exe" option map="$BUILD/serout.map" \
        file "$BUILD/serout.obj" file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/serout.link.log" 2>&1 || { cat "$BUILD/serout.link.log"; return 1; }
    ls -l "$BUILD/serout.exe"
    echo "  CC   dos/tools/vmap.c"
    $CC $CFLAGS -fo="$BUILD/vmap.obj" "$ROOT/dos/tools/vmap.c"
    echo "  LINK vmap.exe"
    wlink system dos name "$BUILD/vmap.exe" option map="$BUILD/vmap.map" \
        file "$BUILD/vmap.obj" file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/vmap.link.log" 2>&1 || { cat "$BUILD/vmap.link.log"; return 1; }
    ls -l "$BUILD/vmap.exe"
    echo "  LINK vdir.exe"
    wlink system dos \
        name "$BUILD/vdir.exe" \
        option map="$BUILD/vdir.map" \
        file "$BUILD/vdir.obj" \
        file "$BUILD/util.obj" \
        file "$BUILD/asm16.obj" \
        > "$BUILD/vdir.link.log" 2>&1 || { cat "$BUILD/vdir.link.log"; return 1; }
    ls -l "$BUILD/vdir.exe"
}

build_i13test() {
    echo "  CC   dos/tools/i13tst.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_i13tst.obj" "$ROOT/dos/tools/i13tst.c"
    echo "  ASM  dos/tools/i13tst.asm"
    nasm -f obj -o "$BUILD/d_i13tst.asm.obj" "$ROOT/dos/tools/i13tst.asm"
    echo "  LINK i13tst.sys"
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/i13tst.sys" \
        option map="$BUILD/i13tst.map", nodefaultlibs \
        file "$BUILD/d_i13tst.asm.obj" \
        file "$BUILD/d_i13tst.obj" \
        file "$BUILD/d_util.obj" \
        file "$BUILD/d_asm16.obj" \
        > "$BUILD/i13tst.link.log" 2>&1 || { cat "$BUILD/i13tst.link.log"; return 1; }
    ls -l "$BUILD/i13tst.sys"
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
i13test)
    build_resident_objs
    build_i13test
    ;;
drv)
    build_resident_objs
    build_driver
    ;;
tools)
    build_common
    build_tools
    ;;
all)
    build_common
    build_probe
    build_tools
    build_resident_objs
    build_driver
    ;;
*)
    echo "usage: $0 [all|probe|drv|tools]"; exit 2;;
esac
echo "=== done ==="
