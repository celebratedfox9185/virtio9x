#!/bin/bash
# build_dos.sh - build everything for the DOS (16-bit real mode) side.
#
#   tools/build_dos.sh            # everything (tools + both drivers)
#   tools/build_dos.sh probe      # the bring-up probe tool
#   tools/build_dos.sh tools      # VDIR / VMAP / SEROUT / VNETINFO
#   tools/build_dos.sh drv        # VBLK.SYS and VSCSI.SYS
#   tools/build_dos.sh i13test    # the INT 13h hook test driver
#
# Needs OpenWatcom (WATCOM env var or ~/tools/ow) and nasm.  No C run-time
# library is linked into the drivers: they define their own entry points, and
# the image is one flat 64K segment whose first bytes are the device header.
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

# A DOS device driver is loaded into ONE 64K segment: anything larger is
# silently truncated by DOS, so the build refuses it.
check_image_size() {
    local f="$1" sz
    sz=$(stat -c%s "$f")
    if [ "$sz" -ge 65536 ]; then
        echo "  ! $f is $sz bytes - over the 64K DOS driver limit"
        return 1
    fi
    echo "  image $f = $sz bytes ($(( (65536 - sz) )) bytes of headroom)"
}

what=${1:-all}

sources_common="util pci16 vq vdev vblk vscsi vrng vnet"

build_common() {
    for f in $sources_common; do
        [ -f "$ROOT/dos/common/$f.c" ] || continue
        echo "  CC   dos/common/$f.c"
        $CC $CFLAGS -fo="$BUILD/$f.obj" "$ROOT/dos/common/$f.c"
    done
    echo "  ASM  dos/common/asm16.asm"
    nasm -f obj -o "$BUILD/asm16.obj" "$ROOT/dos/common/asm16.asm"
}

# the resident objects: no C library, everything in one flat image
build_resident_objs() {
    for f in $sources_common; do
        [ -f "$ROOT/dos/common/$f.c" ] || continue
        [ "$f" = "vq" ] && continue        # per-driver arena, see below
        echo "  CC   (res) dos/common/$f.c"
        $CC $CFLAGS_DRV -fo="$BUILD/d_$f.obj" "$ROOT/dos/common/$f.c"
    done
    echo "  CC   (res) dos/common/vq.c (arena 33280)"
    $CC $CFLAGS_DRV -DVQ_ARENA_BYTES=33280 -fo="$BUILD/d_vq.obj" "$ROOT/dos/common/vq.c"
    echo "  CC   (res) dos/common/vq.c (arena 0)"
    $CC $CFLAGS_DRV -DVQ_ARENA_BYTES=0 -fo="$BUILD/d_vq_noarena.obj" "$ROOT/dos/common/vq.c"
    echo "  ASM  (res) dos/common/asm16.asm"
    nasm -f obj -o "$BUILD/d_asm16.obj" "$ROOT/dos/common/asm16.asm"
}

# build_driver <name> [extra CFLAGS]
#   one driver source (dos/blk/vblk_drv.c) builds both VBLK.SYS and
#   VSCSI.SYS; only the scan and the log tag differ.
build_driver() {
    local name="$1"; shift
    local extra="$*"
    local arena=${VQ_ARENA_BYTES:-33280}

    echo "  CC   dos/blk/vblk_drv.c -> $name.sys"
    $CC $CFLAGS_DRV -DVQ_ARENA_BYTES=$arena $extra \
        -fo="$BUILD/d_vblk_drv.obj" "$ROOT/dos/blk/vblk_drv.c"
    echo "  ASM  dos/common/drvhdr.asm"
    nasm -f obj -o "$BUILD/d_drvhdr.obj" "$ROOT/dos/common/drvhdr.asm"
    echo "  LINK $name.sys"
    local objs=""
    for f in $sources_common; do
        [ -f "$BUILD/d_$f.obj" ] && objs="$objs file $BUILD/d_$f.obj"
    done
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/$name.sys" \
        option map="$BUILD/$name.map", nodefaultlibs \
        file "$BUILD/d_drvhdr.obj" \
        file "$BUILD/d_asm16.obj" \
        $objs \
        file "$BUILD/d_vblk_drv.obj" \
        > "$BUILD/$name.link.log" 2>&1 || { cat "$BUILD/$name.link.log"; return 1; }
    check_image_size "$BUILD/$name.sys"
    ls -l "$BUILD/$name.sys"
}

build_tools() {
    for t in vdir vmap serout; do
        echo "  CC   dos/tools/$t.c"
        $CC $CFLAGS -fo="$BUILD/$t.obj" "$ROOT/dos/tools/$t.c"
        echo "  LINK $t.exe"
        wlink system dos name "$BUILD/$t.exe" option map="$BUILD/$t.map" \
            file "$BUILD/$t.obj" file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
            > "$BUILD/$t.link.log" 2>&1 || { cat "$BUILD/$t.link.log"; return 1; }
        ls -l "$BUILD/$t.exe"
    done
    echo "  CC   dos/tools/rngtest.c"
    $CC $CFLAGS -fo="$BUILD/rngtest.obj" "$ROOT/dos/tools/rngtest.c"
    echo "  LINK rngtest.exe"
    wlink system dos name "$BUILD/rngtest.exe" option map="$BUILD/rngtest.map" \
        file "$BUILD/rngtest.obj" file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/rngtest.link.log" 2>&1 || { cat "$BUILD/rngtest.link.log"; return 1; }
    ls -l "$BUILD/rngtest.exe"
    echo "  CC   dos/tools/vsertest.c"
    $CC $CFLAGS -fo="$BUILD/vsertest.obj" "$ROOT/dos/tools/vsertest.c"
    echo "  LINK vsertest.exe"
    wlink system dos name "$BUILD/vsertest.exe" option map="$BUILD/vsertest.map" \
        file "$BUILD/vsertest.obj" file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/vsertest.link.log" 2>&1 || { cat "$BUILD/vsertest.link.log"; return 1; }
    ls -l "$BUILD/vsertest.exe"
    echo "  CC   dos/tools/i13read.c"
    $CC $CFLAGS -fo="$BUILD/i13read.obj" "$ROOT/dos/tools/i13read.c"
    echo "  LINK i13read.exe"
    wlink system dos name "$BUILD/i13read.exe" option map="$BUILD/i13read.map" \
        file "$BUILD/i13read.obj" file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/i13read.link.log" 2>&1 || { cat "$BUILD/i13read.link.log"; return 1; }
    ls -l "$BUILD/i13read.exe"
    if [ -f "$ROOT/dos/tools/vnetinfo.c" ]; then
        echo "  CC   dos/tools/vnetinfo.c"
        $CC $CFLAGS -fo="$BUILD/vnetinfo.obj" "$ROOT/dos/tools/vnetinfo.c"
        echo "  LINK vnetinfo.exe"
        wlink system dos name "$BUILD/vnetinfo.exe" option map="$BUILD/vnetinfo.map" \
            file "$BUILD/vnetinfo.obj" file "$BUILD/net.obj" \
            file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
            > "$BUILD/vnetinfo.link.log" 2>&1 || { cat "$BUILD/vnetinfo.link.log"; return 1; }
        ls -l "$BUILD/vnetinfo.exe"
    fi
}

build_nettest() {
    echo "  CC   dos/tools/vnettest.c"
    $CC $CFLAGS -fo="$BUILD/vnettest.obj" "$ROOT/dos/tools/vnettest.c"
    echo "  LINK vnettest.exe"
    wlink system dos name "$BUILD/vnettest.exe" option map="$BUILD/vnettest.map" \
        file "$BUILD/vnettest.obj" file "$BUILD/util.obj" file "$BUILD/pci16.obj" \
        file "$BUILD/vq.obj" file "$BUILD/vdev.obj" file "$BUILD/vnet.obj" \
        file "$BUILD/asm16.obj" \
        > "$BUILD/vnettest.link.log" 2>&1 || { cat "$BUILD/vnettest.link.log"; return 1; }
    ls -l "$BUILD/vnettest.exe"
}

# VRNG.SYS - virtio-rng character device: the front end (dos/common/vrng.c)
# plus the DOS wrapper (dos/rng/vrng_drv.c + vrng_hdr.asm)
build_vrng() {
    echo "  CC   dos/rng/vrng_drv.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vrng_drv.obj" "$ROOT/dos/rng/vrng_drv.c"
    echo "  ASM  dos/rng/vrng_hdr.asm"
    nasm -f obj -o "$BUILD/d_vrng_hdr.obj" "$ROOT/dos/rng/vrng_hdr.asm"
    echo "  LINK vrng.sys"
    local objs=""
    for f in $sources_common; do
        [ -f "$BUILD/d_$f.obj" ] && objs="$objs file $BUILD/d_$f.obj"
    done
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/vrng.sys" \
        option map="$BUILD/vrng.map", nodefaultlibs \
        file "$BUILD/d_vrng_hdr.obj" \
        file "$BUILD/d_asm16.obj" \
        $objs \
        file "$BUILD/d_vrng_drv.obj" \
        > "$BUILD/vrng.link.log" 2>&1 || { cat "$BUILD/vrng.link.log"; return 1; }
    check_image_size "$BUILD/vrng.sys"
    ls -l "$BUILD/vrng.sys"
}

# VIRTCON.SYS - virtio-console as a DOS character device: the front end
# (dos/common/vserial.c) plus the DOS wrapper (dos/serial/vserial_drv.c +
# vserial_hdr.asm).  The two rings need ~56K, which is why this driver takes
# its arena from DOS (dos_alloc) instead of its own 64K segment.
build_vserial() {
    echo "  CC   dos/serial/vserial_drv.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vserial_drv.obj" "$ROOT/dos/serial/vserial_drv.c"
    echo "  ASM  dos/serial/vserial_hdr.asm"
    nasm -f obj -o "$BUILD/d_vserial_hdr.obj" "$ROOT/dos/serial/vserial_hdr.asm"
    echo "  CC   dos/common/vserial.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vserial.obj" "$ROOT/dos/common/vserial.c"
    echo "  LINK vserial.sys"
    local objs=""
    for f in $sources_common; do
        [ -f "$BUILD/d_$f.obj" ] && objs="$objs file $BUILD/d_$f.obj"
    done
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/vserial.sys" \
        option map="$BUILD/vserial.map", nodefaultlibs \
        file "$BUILD/d_vserial_hdr.obj" \
        file "$BUILD/d_asm16.obj" \
        $objs \
        file "$BUILD/d_vserial.obj" \
        file "$BUILD/d_vserial_drv.obj" \
        > "$BUILD/vserial.link.log" 2>&1 || { cat "$BUILD/vserial.link.log"; return 1; }
    check_image_size "$BUILD/vserial.sys"
    ls -l "$BUILD/vserial.sys"
}

# VNET.SYS - virtio-net packet driver: the front end (dos/common/vnet.c)
# plus the DOS wrapper (dos/net/vnet_drv.c + vnet_hdr.asm)
build_vnet() {
    echo "  CC   dos/net/vnet_drv.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vnet_drv.obj" "$ROOT/dos/net/vnet_drv.c"
    echo "  ASM  dos/net/vnet_hdr.asm"
    nasm -f obj -o "$BUILD/d_vnet_hdr.obj" "$ROOT/dos/net/vnet_hdr.asm"
    echo "  LINK vnet.sys"
    local objs=""
    for f in $sources_common; do
        [ "$f" = "vq" ] && continue
        [ -f "$BUILD/d_$f.obj" ] && objs="$objs file $BUILD/d_$f.obj"
    done
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/vnet.sys" \
        option map="$BUILD/vnet.map", nodefaultlibs \
        file "$BUILD/d_vnet_hdr.obj" \
        file "$BUILD/d_asm16.obj" \
        $objs \
        file "$BUILD/d_vq_noarena.obj" \
        file "$BUILD/d_vnet_drv.obj" \
        > "$BUILD/vnet.link.log" 2>&1 || { cat "$BUILD/vnet.link.log"; return 1; }
    check_image_size "$BUILD/vnet.sys"
    ls -l "$BUILD/vnet.sys"
}

# the packet driver client test (talks to VNET.SYS through INT 0x60)
build_pkttest() {
    echo "  CC   dos/tools/pkttest.c"
    $CC $CFLAGS -fo="$BUILD/pkttest.obj" "$ROOT/dos/tools/pkttest.c"
    echo "  ASM  dos/tools/pkttest.asm"
    nasm -f obj -o "$BUILD/pkttest_asm.obj" "$ROOT/dos/tools/pkttest.asm"
    echo "  LINK pkttest.exe"
    wlink system dos name "$BUILD/pkttest.exe" option map="$BUILD/pkttest.map" \
        file "$BUILD/pkttest.obj" file "$BUILD/pkttest_asm.obj" \
        file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/pkttest.link.log" 2>&1 || { cat "$BUILD/pkttest.link.log"; return 1; }
    ls -l "$BUILD/pkttest.exe"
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

# V9PTEST - the virtio-9p 9P2000.L client (dos/common/v9p.c): attaches the
# host share, lists the root and reads one file
build_v9p() {
    echo "  CC   dos/common/v9p.c"
    $CC $CFLAGS -fo="$BUILD/v9p.obj" "$ROOT/dos/common/v9p.c"
    echo "  CC   dos/tools/v9ptest.c"
    $CC $CFLAGS -fo="$BUILD/v9ptest.obj" "$ROOT/dos/tools/v9ptest.c"
    echo "  LINK v9ptest.exe"
    wlink system dos name "$BUILD/v9ptest.exe" option map="$BUILD/v9ptest.map" \
        file "$BUILD/v9ptest.obj" file "$BUILD/v9p.obj" \
        file "$BUILD/util.obj" file "$BUILD/pci16.obj" file "$BUILD/vq.obj" \
        file "$BUILD/vdev.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/v9ptest.link.log" 2>&1 || { cat "$BUILD/v9ptest.link.log"; return 1; }
    ls -l "$BUILD/v9ptest.exe"
}

build_probe() {
    echo "  CC   dos/tools/vprobe.c"
    $CC $CFLAGS -fo="$BUILD/vprobe.obj" "$ROOT/dos/tools/vprobe.c"
    echo "  LINK vprobe.exe"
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
tools)
    build_common
    build_tools
    ;;
drv)
    build_resident_objs
    build_driver vblk
    build_driver vscsi -DVSCSI_ONLY
    build_vserial
    ;;
vblk)
    build_resident_objs
    build_driver vblk
    ;;
vscsi)
    build_resident_objs
    build_driver vscsi -DVSCSI_ONLY
    ;;
vrng)
    build_resident_objs
    build_vrng
    ;;
vserial)
    build_resident_objs
    build_vserial
    ;;
vnet)
    build_resident_objs
    build_vnet
    build_common
    build_pkttest
    ;;
i13test)
    build_resident_objs
    build_i13test
    ;;
nettest)
    build_common
    build_nettest
    ;;
v9p)
    build_common
    build_v9p
    ;;
all)
    build_common
    build_probe
    build_nettest
    build_v9p
    build_tools
    build_resident_objs
    build_driver vblk
    build_driver vscsi -DVSCSI_ONLY
    build_vrng
    build_vserial
    ;;
*)
    echo "usage: $0 [all|probe|tools|drv|vblk|vscsi|i13test|nettest]"; exit 2;;
esac
echo "=== done ==="
