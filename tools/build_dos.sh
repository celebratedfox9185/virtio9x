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

    echo "  CC   dos/blk/vblk_drv.c -> $name.sys"
    $CC $CFLAGS_DRV $extra \
        -fo="$BUILD/d_vblk_drv.obj" "$ROOT/dos/blk/vblk_drv.c"
    echo "  ASM  dos/common/drvhdr.asm"
    nasm -f obj -o "$BUILD/d_drvhdr.obj" "$ROOT/dos/common/drvhdr.asm"
    echo "  LINK $name.sys"
    # The queue arena is NOT in the image: the driver reserves memory past its
    # own end at INIT and hands that to vq_set_arena(), so vq.c is built with
    # no static arena.  It used to be the other way round, and at 65 487 of
    # 65 536 bytes the image had no room left for the block-size work (a DOS
    # .SYS is one 64K segment and DOS truncates anything larger without a
    # word).  The resident footprint is the same; the code segment is what
    # gained the room.
    local objs=""
    for f in $sources_common; do
        [ "$f" = "vq" ] && continue
        [ -f "$BUILD/d_$f.obj" ] && objs="$objs file $BUILD/d_$f.obj"
    done
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/$name.sys" \
        option map="$BUILD/$name.map", nodefaultlibs \
        file "$BUILD/d_drvhdr.obj" \
        file "$BUILD/d_asm16.obj" \
        $objs \
        file "$BUILD/d_vq_noarena.obj" \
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

# VCDROM.SYS - a virtio-scsi CD-ROM as a DOS CD-ROM device driver: the
# MSCDEX character device interface (dos/scsi/vcdrom_drv.c) over the
# virtio-scsi front end (dos/common/vscsi.c) over the legacy transport.  Its
# request queue ring does not fit the 64K segment next to the code, so the
# driver reserves resident memory for it (vq.c is built with no static arena)
# and hands it to the allocator at INIT - the VIRTCON.SYS arrangement.
build_vcdrom() {
    echo "  CC   dos/scsi/vcdrom_drv.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vcdrom_drv.obj" "$ROOT/dos/scsi/vcdrom_drv.c"
    echo "  ASM  dos/scsi/vcdrom_hdr.asm"
    nasm -f obj -o "$BUILD/d_vcdrom_hdr.obj" "$ROOT/dos/scsi/vcdrom_hdr.asm"
    echo "  LINK vcdrom.sys"
    local objs=""
    for f in $sources_common; do
        [ "$f" = "vq" ] && continue
        [ -f "$BUILD/d_$f.obj" ] && objs="$objs file $BUILD/d_$f.obj"
    done
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/vcdrom.sys" \
        option map="$BUILD/vcdrom.map", nodefaultlibs \
        file "$BUILD/d_vcdrom_hdr.obj" \
        file "$BUILD/d_asm16.obj" \
        $objs \
        file "$BUILD/d_vq_noarena.obj" \
        file "$BUILD/d_vcdrom_drv.obj" \
        > "$BUILD/vcdrom.link.log" 2>&1 || { cat "$BUILD/vcdrom.link.log"; return 1; }
    check_image_size "$BUILD/vcdrom.sys"
    ls -l "$BUILD/vcdrom.sys"
}

# VASPI.SYS - the ASPI manager: a character device ("SCSIMGR$") whose
# IOCTL-read hands a client the address of the SRB entry point, and the SRB
# commands themselves over the same virtio-scsi front end.  Same arena
# arrangement as VCDROM.SYS.
build_vaspi() {
    echo "  CC   dos/scsi/vaspi_drv.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vaspi_drv.obj" "$ROOT/dos/scsi/vaspi_drv.c"
    echo "  ASM  dos/scsi/vaspi_hdr.asm"
    nasm -f obj -o "$BUILD/d_vaspi_hdr.obj" "$ROOT/dos/scsi/vaspi_hdr.asm"
    echo "  LINK vaspi.sys"
    local objs=""
    for f in $sources_common; do
        [ "$f" = "vq" ] && continue
        [ -f "$BUILD/d_$f.obj" ] && objs="$objs file $BUILD/d_$f.obj"
    done
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/vaspi.sys" \
        option map="$BUILD/vaspi.map", nodefaultlibs \
        file "$BUILD/d_vaspi_hdr.obj" \
        file "$BUILD/d_asm16.obj" \
        $objs \
        file "$BUILD/d_vq_noarena.obj" \
        file "$BUILD/d_vaspi_drv.obj" \
        > "$BUILD/vaspi.link.log" 2>&1 || { cat "$BUILD/vaspi.link.log"; return 1; }
    check_image_size "$BUILD/vaspi.sys"
    ls -l "$BUILD/vaspi.sys"
}

# CDTEST.EXE - the MSCDEX client side of the CD-ROM test: it finds the
# driver's device header (Microsoft's documented path: open the device, IOCTL
# 4402h), asks the driver for the header address and drives it exactly the way
# MSCDEX does (the IOCTL group and READ LONG), then reads the ISO-9660 primary
# volume descriptor off the disc through it
build_cdtest() {
    echo "  CC   dos/tools/cdtest.c"
    $CC $CFLAGS -fo="$BUILD/cdtest.obj" "$ROOT/dos/tools/cdtest.c"
    echo "  ASM  dos/tools/drvcall.asm"
    nasm -f obj -o "$BUILD/drvcall.obj" "$ROOT/dos/tools/drvcall.asm"
    echo "  LINK cdtest.exe"
    wlink system dos name "$BUILD/cdtest.exe" option map="$BUILD/cdtest.map" \
        file "$BUILD/cdtest.obj" file "$BUILD/drvcall.obj" \
        file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/cdtest.link.log" 2>&1 || { cat "$BUILD/cdtest.link.log"; return 1; }
    ls -l "$BUILD/cdtest.exe"
}

# ASPITEST.EXE - the ASPI client side: get the entry point the documented way
# (open "SCSIMGR$", IOCTL-read the address), then HA_INQUIRY, GET_DEV_TYPE and
# EXECUTE_SCSI commands against the SRB interface
build_aspitest() {
    echo "  CC   dos/tools/aspitest.c"
    $CC $CFLAGS -fo="$BUILD/aspitest.obj" "$ROOT/dos/tools/aspitest.c"
    echo "  ASM  dos/tools/drvcall.asm"
    nasm -f obj -o "$BUILD/drvcall.obj" "$ROOT/dos/tools/drvcall.asm"
    echo "  LINK aspitest.exe"
    wlink system dos name "$BUILD/aspitest.exe" option map="$BUILD/aspitest.map" \
        file "$BUILD/aspitest.obj" file "$BUILD/drvcall.obj" \
        file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/aspitest.link.log" 2>&1 || { cat "$BUILD/aspitest.link.log"; return 1; }
    ls -l "$BUILD/aspitest.exe"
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
    # this tool keeps the legacy-only build of the 9P client and the core: a
    # 1024-entry legacy ring is 36K and it carries its own arena (the version
    # that also knows the modern transport is VFATTEST.EXE, which takes its
    # arena from DOS instead)
    echo "  LINK v9ptest.exe"
    wlink system dos name "$BUILD/v9ptest.exe" option map="$BUILD/v9ptest.map" \
        file "$BUILD/v9ptest.obj" file "$BUILD/v9p.obj" \
        file "$BUILD/util.obj" file "$BUILD/pci16.obj" file "$BUILD/vq.obj" \
        file "$BUILD/vdev.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/v9ptest.link.log" 2>&1 || { cat "$BUILD/v9ptest.link.log"; return 1; }
    ls -l "$BUILD/v9ptest.exe"
}

# The modern (virtio 1.0) transport, for the drivers and tools that drive a
# modern-only device (virtio-input, virtio-fs).  vdev.c and v9p.c have to be
# compiled *with* -DWITH_MODERN for this, which is why they are rebuilt here
# rather than shared with the legacy drivers: it keeps those images small
# (a DOS driver has 64K to live in) and it costs only a few seconds.
build_modern_shared() {
    echo "  CC   (mod) dos/common/vdev.c"
    $CC $CFLAGS -DWITH_MODERN -fo="$BUILD/m_vdev.obj" "$ROOT/dos/common/vdev.c"
    echo "  CC   (mod) dos/common/v9p.c"
    $CC $CFLAGS -DWITH_MODERN -fo="$BUILD/m_v9p.obj" "$ROOT/dos/common/v9p.c"
    echo "  CC   (mod) dos/common/virtio1.c"
    $CC $CFLAGS $1 -fo="$BUILD/virtio1.obj" "$ROOT/dos/common/virtio1.c"
    echo "  ASM  (mod) dos/common/flat16.asm"
    nasm -f obj -o "$BUILD/flat16.obj" "$ROOT/dos/common/flat16.asm"
}

# V9PFAT.SYS - the host directory as a DOS drive: the 9P client (v9p.c) under
# the vfs layer under the FAT synthesis under a DOS block device driver.  This
# is a .SYS, so every object is the resident variant (-zl, no C run-time) and
# the image has to fit one 64K segment.
build_v9pfat() {
    echo "  CC   (res) dos/common/v9p.c (-DWITH_MODERN)"
    $CC $CFLAGS_DRV -DWITH_MODERN -fo="$BUILD/d_m_v9p.obj" "$ROOT/dos/common/v9p.c"
    echo "  CC   (res) dos/common/vdev.c (-DWITH_MODERN)"
    $CC $CFLAGS_DRV -DWITH_MODERN -fo="$BUILD/d_m_vdev.obj" "$ROOT/dos/common/vdev.c"
    echo "  CC   (res) dos/common/vfs.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vfs.obj" "$ROOT/dos/common/vfs.c"
    echo "  CC   (res) dos/common/vfat.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_vfat.obj" "$ROOT/dos/common/vfat.c"
    echo "  CC   (res) dos/common/virtio1.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_virtio1.obj" "$ROOT/dos/common/virtio1.c"
    echo "  CC   (res) dos/common/vq.c (no arena: a modern queue is small)"
    $CC $CFLAGS_DRV -DVQ_ARENA_BYTES=0 -fo="$BUILD/d_vq_noarena.obj" \
        "$ROOT/dos/common/vq.c"
    echo "  CC   (res) dos/9p/v9pfat_drv.c"
    $CC $CFLAGS_DRV -fo="$BUILD/d_v9pfat_drv.obj" "$ROOT/dos/9p/v9pfat_drv.c"
    echo "  ASM  (res) dos/common/drvhdr.asm"
    nasm -f obj -o "$BUILD/d_drvhdr.obj" "$ROOT/dos/common/drvhdr.asm"
    echo "  ASM  (res) dos/common/flat16.asm"
    nasm -f obj -o "$BUILD/d_flat16.obj" "$ROOT/dos/common/flat16.asm"
    echo "  LINK v9pfat.sys"
    wlink format raw bin \
        order clname HEADER clname DATA clname BSS clname CODE clname ZZZ \
        name "$BUILD/v9pfat.sys" \
        option map="$BUILD/v9pfat.map", nodefaultlibs \
        file "$BUILD/d_drvhdr.obj" \
        file "$BUILD/d_asm16.obj" \
        file "$BUILD/d_util.obj" \
        file "$BUILD/d_pci16.obj" \
        file "$BUILD/d_m_vdev.obj" \
        file "$BUILD/d_vq_noarena.obj" \
        file "$BUILD/d_m_v9p.obj" \
        file "$BUILD/d_vfs.obj" \
        file "$BUILD/d_vfat.obj" \
        file "$BUILD/d_virtio1.obj" \
        file "$BUILD/d_flat16.obj" \
        file "$BUILD/d_v9pfat_drv.obj" \
        > "$BUILD/v9pfat.link.log" 2>&1 || { cat "$BUILD/v9pfat.link.log"; return 1; }
    check_image_size "$BUILD/v9pfat.sys"
    ls -l "$BUILD/v9pfat.sys"
}

# VFATTEST.EXE - the host directory as a synthesised FAT16 volume: the 9P
# client (v9p.c) under the VFS layer (vfs.c) under the FAT synthesis (vfat.c)
build_vfattest() {
    echo "  CC   dos/common/vfs.c"
    $CC $CFLAGS -fo="$BUILD/vfs.obj" "$ROOT/dos/common/vfs.c"
    echo "  CC   dos/common/vfat.c"
    $CC $CFLAGS -fo="$BUILD/vfat.obj" "$ROOT/dos/common/vfat.c"
    echo "  CC   dos/tools/vfattest.c"
    $CC $CFLAGS -fo="$BUILD/vfattest.obj" "$ROOT/dos/tools/vfattest.c"
    # this tool asks DOS for its queue arena instead of carrying one in
    # DGROUP: a 1024-entry legacy ring is 36K, and the tool also holds the
    # event-free index and the 9P buffers
    echo "  CC   (res) dos/common/vq.c (no arena)"
    $CC $CFLAGS -DVQ_ARENA_BYTES=0 -fo="$BUILD/vq_noarena.obj" \
        "$ROOT/dos/common/vq.c"
    build_modern_shared -DVQ1_ARENA_BYTES=0
    echo "  LINK vfattest.exe"
    wlink system dos option stack=16384 \
        name "$BUILD/vfattest.exe" option map="$BUILD/vfattest.map" \
        file "$BUILD/vfattest.obj" file "$BUILD/vfat.obj" file "$BUILD/vfs.obj" \
        file "$BUILD/m_v9p.obj" file "$BUILD/vq_noarena.obj" \
        file "$BUILD/util.obj" file "$BUILD/pci16.obj" file "$BUILD/m_vdev.obj" \
        file "$BUILD/virtio1.obj" file "$BUILD/flat16.obj" \
        file "$BUILD/asm16.obj" \
        > "$BUILD/vfattest.link.log" 2>&1 || { cat "$BUILD/vfattest.link.log"; return 1; }
    ls -l "$BUILD/vfattest.exe"
}

# VINPUT.EXE - the virtio-input test tool.  virtio-input is modern-only, so
# this links the virtio 1.0 transport (dos/common/virtio1.c) and the
# unreal-mode window (dos/common/flat16.asm) as well
build_vinput() {
    echo "  CC   dos/common/virtio1.c"
    $CC $CFLAGS -fo="$BUILD/virtio1.obj" "$ROOT/dos/common/virtio1.c"
    echo "  CC   dos/common/vinput.c"
    $CC $CFLAGS -fo="$BUILD/vinput.obj" "$ROOT/dos/common/vinput.c"
    echo "  CC   dos/tools/vinput.c"
    $CC $CFLAGS -fo="$BUILD/vinputtst.obj" "$ROOT/dos/tools/vinput.c"
    build_modern_shared
    echo "  LINK vinput.exe"
    wlink system dos name "$BUILD/vinput.exe" option map="$BUILD/vinput.map" \
        file "$BUILD/vinputtst.obj" file "$BUILD/vinput.obj" \
        file "$BUILD/virtio1.obj" file "$BUILD/vq.obj" \
        file "$BUILD/util.obj" file "$BUILD/pci16.obj" file "$BUILD/m_vdev.obj" \
        file "$BUILD/vblk.obj" file "$BUILD/vscsi.obj" file "$BUILD/vrng.obj" \
        file "$BUILD/flat16.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/vinput.link.log" 2>&1 || { cat "$BUILD/vinput.link.log"; return 1; }
    ls -l "$BUILD/vinput.exe"
}

# VMOUSE.EXE - the resident INT 33h mouse driver fed by virtio-input, plus
# MOUSTEST.EXE, the program that calls the DOS mouse API.  Two things make
# this build different from the other tools: the TSR has to be an .EXE that
# keeps its whole block resident (every buffer it uses lives in its own data
# segment), and the INT 33h call/entry stubs are assembly
build_vmouse() {
    echo "  CC   dos/input/vmouse_tsr.c"
    $CC $CFLAGS -fo="$BUILD/vmouse_tsr.obj" "$ROOT/dos/input/vmouse_tsr.c"
    echo "  ASM  dos/input/vmouse_int.asm"
    nasm -f obj -o "$BUILD/vmouse_int.obj" "$ROOT/dos/input/vmouse_int.asm"
    echo "  CC   dos/tools/mousetest.c"
    $CC $CFLAGS -fo="$BUILD/mousetest.obj" "$ROOT/dos/tools/mousetest.c"
    echo "  ASM  dos/tools/mouseint.asm"
    nasm -f obj -o "$BUILD/mouseint.obj" "$ROOT/dos/tools/mouseint.asm"
    # the TSR keeps its whole data segment resident, and vq.c's static arena
    # is 36K of it; a virtio-input device is modern-only, so the legacy path
    # (which that arena exists for) is never taken here - build vq.c without
    # it and hand DOS 36K of memory back
    echo "  CC   (res) dos/common/vq.c (no arena)"
    $CC $CFLAGS -DVQ_ARENA_BYTES=0 -fo="$BUILD/vq_noarena.obj" \
        "$ROOT/dos/common/vq.c"
    build_modern_shared
    echo "  LINK vmouse.exe"
    wlink system dos name "$BUILD/vmouse.exe" option map="$BUILD/vmouse.map" \
        file "$BUILD/vmouse_tsr.obj" file "$BUILD/vmouse_int.obj" \
        file "$BUILD/vinput.obj" file "$BUILD/virtio1.obj" \
        file "$BUILD/vq_noarena.obj" \
        file "$BUILD/util.obj" file "$BUILD/pci16.obj" file "$BUILD/m_vdev.obj" \
        file "$BUILD/flat16.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/vmouse.link.log" 2>&1 || { cat "$BUILD/vmouse.link.log"; return 1; }
    ls -l "$BUILD/vmouse.exe"
    echo "  LINK mousetest.exe"
    wlink system dos name "$BUILD/mousetest.exe" option map="$BUILD/mousetest.map" \
        file "$BUILD/mousetest.obj" file "$BUILD/mouseint.obj" \
        file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/mousetest.link.log" 2>&1 || { cat "$BUILD/mousetest.link.log"; return 1; }
    ls -l "$BUILD/mousetest.exe"
}

# FLATEST - the unreal-mode window above 1 MB (dos/common/flat16.asm): a
# modern virtio device keeps its configuration windows in a memory BAR that
# real mode cannot reach with a 16-bit offset
# VGPU.EXE - virtio-gpu as a DOS VBE display driver: a resident INT 10h
# provider (dos/gpu/vgpu_tsr.c) over the virtio-gpu core (dos/common/vgpu.c).
# The device is modern-only, so the virtio 1.0 transport and the unreal-mode
# window come along - and so do flat_copy/flat_fill, which move a framebuffer
# between the banked window in conventional memory and the shadow above 1 MB.
build_vgpu() {
    echo "  CC   dos/common/vgpu.c"
    $CC $CFLAGS -fo="$BUILD/vgpu.obj" "$ROOT/dos/common/vgpu.c"
    echo "  CC   dos/gpu/vgpu_tsr.c"
    $CC $CFLAGS -fo="$BUILD/vgpu_tsr.obj" "$ROOT/dos/gpu/vgpu_tsr.c"
    echo "  ASM  dos/gpu/vgpu_int.asm"
    nasm -f obj -o "$BUILD/vgpu_int.obj" "$ROOT/dos/gpu/vgpu_int.asm"
    echo "  CC   (res) dos/common/vq.c (no arena)"
    $CC $CFLAGS -DVQ_ARENA_BYTES=0 -fo="$BUILD/vq_noarena.obj" \
        "$ROOT/dos/common/vq.c"
    build_modern_shared
    echo "  LINK vgpu.exe"
    wlink system dos option stack=4096 \
        name "$BUILD/vgpu.exe" option map="$BUILD/vgpu.map" \
        file "$BUILD/vgpu_tsr.obj" file "$BUILD/vgpu.obj" \
        file "$BUILD/vgpu_int.obj" file "$BUILD/virtio1.obj" \
        file "$BUILD/vq_noarena.obj" \
        file "$BUILD/util.obj" file "$BUILD/pci16.obj" file "$BUILD/m_vdev.obj" \
        file "$BUILD/flat16.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/vgpu.link.log" 2>&1 || { cat "$BUILD/vgpu.link.log"; return 1; }
    ls -l "$BUILD/vgpu.exe"
    echo "  LINK vgputest.exe"
    echo "  CC   dos/tools/vgputest.c"
    $CC $CFLAGS -fo="$BUILD/vgputest.obj" "$ROOT/dos/tools/vgputest.c"
    echo "  ASM  dos/tools/vbeint.asm"
    nasm -f obj -o "$BUILD/vbeint.obj" "$ROOT/dos/tools/vbeint.asm"
    wlink system dos option stack=8192 \
        name "$BUILD/vgputest.exe" option map="$BUILD/vgputest.map" \
        file "$BUILD/vgputest.obj" file "$BUILD/vbeint.obj" \
        file "$BUILD/util.obj" file "$BUILD/asm16.obj" \
        file "$BUILD/flat16.obj" \
        > "$BUILD/vgputest.link.log" 2>&1 || { cat "$BUILD/vgputest.link.log"; return 1; }
    ls -l "$BUILD/vgputest.exe"
}

# E820TEST - the firmware's own memory map, which is where the display
# driver's framebuffer comes from (dos/gpu/vgpu_tsr.c trades "no room above
# 1 MB" for a diagnostic; this tool is the other half of that trade)
build_e820test() {
    echo "  CC   dos/tools/e820test.c"
    $CC $CFLAGS -fo="$BUILD/e820test.obj" "$ROOT/dos/tools/e820test.c"
    echo "  LINK e820test.exe"
    wlink system dos name "$BUILD/e820test.exe" option map="$BUILD/e820test.map" \
        file "$BUILD/e820test.obj" file "$BUILD/util.obj" \
        file "$BUILD/asm16.obj" \
        > "$BUILD/e820test.link.log" 2>&1 || { cat "$BUILD/e820test.link.log"; return 1; }
    ls -l "$BUILD/e820test.exe"
}

build_flatest() {
    echo "  CC   dos/tools/flatest.c"
    $CC $CFLAGS -fo="$BUILD/flatest.obj" "$ROOT/dos/tools/flatest.c"
    echo "  ASM  dos/common/flat16.asm"
    nasm -f obj -o "$BUILD/flat16.obj" "$ROOT/dos/common/flat16.asm"
    echo "  LINK flatest.exe"
    wlink system dos name "$BUILD/flatest.exe" option map="$BUILD/flatest.map" \
        file "$BUILD/flatest.obj" file "$BUILD/util.obj" \
        file "$BUILD/flat16.obj" file "$BUILD/asm16.obj" \
        > "$BUILD/flatest.link.log" 2>&1 || { cat "$BUILD/flatest.link.log"; return 1; }
    ls -l "$BUILD/flatest.exe"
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
vcdrom)
    build_resident_objs
    build_vcdrom
    build_cdtest
    ;;
vaspi)
    build_resident_objs
    build_vaspi
    build_common
    build_aspitest
    ;;
nettest)
    build_common
    build_nettest
    ;;
v9p)
    build_common
    build_v9p
    ;;
vfat)
    build_common
    build_v9p
    build_vfattest
    ;;
v9pfat)
    build_common
    build_resident_objs
    build_v9pfat
    ;;
flattest)
    build_common
    build_flatest
    ;;
e820)
    build_common
    build_e820test
    ;;
vgpu)
    build_common
    build_vgpu
    ;;
input)
    build_common
    build_vinput
    ;;
vmouse)
    build_common
    build_vinput
    build_vmouse
    ;;
all)
    build_common
    build_probe
    build_nettest
    build_v9p
    build_vfattest
    build_flatest
    build_vgpu
    build_e820test
    build_vinput
    build_vmouse
    build_tools
    build_resident_objs
    build_driver vblk
    build_driver vscsi -DVSCSI_ONLY
    build_vrng
    build_vserial
    # VNET.SYS, PKTTEST.EXE and V9PFAT.SYS were missing from this list until
    # 2026-12-25, and `tests/run_all.sh` builds with `all`: the pkt test ran a
    # VNET.SYS from three days earlier, so a change to the net driver could not
    # have shown up in it (it did not, on q35, where the stale image placed its
    # BAR at 0x2000 outside the port's window and the test failed for a reason
    # that no longer existed).  Everything the suite boots is built here now -
    # the usage line below is the check: a test whose artefact is missing from
    # `all` is a test that cannot say anything.
    build_vnet
    build_pkttest
    build_v9pfat
    build_vcdrom
    build_cdtest
    build_vaspi
    build_aspitest
    ;;
*)
    echo "usage: $0 [all|probe|tools|drv|vblk|vscsi|vrng|vserial|vnet|vcdrom|vaspi|i13test|nettest|v9p|vfat|v9pfat|flattest|e820|vgpu|input|vmouse]"; exit 2;;
esac
echo "=== done ==="
