#!/bin/bash
# build_win9x.sh - build the Windows 9x drivers (SCSI miniport .MPD, VxD).
#
#   tools/build_win9x.sh            # build everything
#   tools/build_win9x.sh scsi       # only the virtio-scsi miniport
#   tools/build_win9x.sh blk        # only the virtio-blk miniport
#   tools/build_win9x.sh net        # only the virtio-net NDIS 4.0 miniport
#   tools/build_win9x.sh serial     # only the virtio-console VxD
#   tools/build_win9x.sh input      # only the virtio-input VxD
#   tools/build_win9x.sh gpu        # only the virtio-gpu VxD
#   tools/build_win9x.sh 9p         # only the virtio-9p VxD (the DOS client,
#                                   #   compiled for the 9x transport)
#   tools/build_win9x.sh rng        # only the entropy VxD
#
# The `net` target is the one that needs no DDK at all: the NDIS 4.0 interface
# header is this tree's own (win9x/inc/ndis4x.h) and the import library is
# generated from the objects with tools/mkimplib.py, because the 9x DDK ships
# no NDIS library a Watcom link can read.
#
# Needs OpenWatcom (WATCOM env var or ~/tools/ow), nasm, and the Windows 9x
# DDK headers + scsiport.lib.  The DDK is not redistributable, so it is not in
# this tree: point DDKROOT at an unpacked 9x DDK (the "Windows 98 DDK" CD, for
# instance) or set DDKINC/DDKLIB directly.
#
#   DDKROOT=~/ddk/win98ddk        (expects $DDKROOT/inc and $DDKROOT/lib)
#
# Two things about the 9x world that the flags below encode (both were
# established against a shipping 9x driver rather than guessed; see
# docs/win9x-plan.md):
#
#  * A 9x SCSI miniport is a **PE** image - subsystem 1 (native), image base
#    0x10000, an exported `DriverEntry` and its imports resolved by name from
#    SCSIPORT.SYS (the RDC IDENT driver's bin/9X/IDENT9X.MPD is exactly this,
#    and its linker response file -subsystem:native,4.00 is what
#    `format windows nt` + `runtime native=4.0` reproduce).  It is *not* an LE
#    VxD, which is why the DDK's COFF import library is unusable with
#    `format windows vxd` (wlink: "export and import records not valid for a
#    Windows VxD dynamic link library").
#  * The ScsiPort services use Microsoft's __stdcall (the DDK's library defines
#    _ScsiPortInitialize@16, and its makefiles pass cl -Gz), so the 9x objects
#    are compiled with -ecd as well.  wlink's export and start directives cannot
#    name a symbol that contains '@' (it introduces a response file), so the
#    miniport entry point carries an explicit name template -
#    `#pragma aux DriverEntry "_*"` - which keeps the calling convention and
#    drops the decoration.
set -e

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
WATCOM=${WATCOM:-$HOME/tools/ow}
export WATCOM
export PATH="$WATCOM/binl:$PATH"
export INCLUDE="$WATCOM/h"

DDKROOT=${DDKROOT:-$HOME/ddk/win98ddk}
DDKINC=${DDKINC:-$DDKROOT/inc}
DDKLIB=${DDKLIB:-$DDKROOT/lib}

# -ecd: __stdcall by default (the DDK's convention, see the notes above)
# -s:   no stack-overflow checks (there is no C run time to provide __CHK)
CFLAGS="-bt=nt -zq -3s -zl -s -ecd -w3 -I$ROOT/win9x/inc -I$ROOT/win9x/common"
CC="wcc386"

mkdir -p "$BUILD"

have_ddk() {
    if [ ! -f "$DDKINC/miniport.h" ] || [ ! -f "$DDKINC/srb.h" ]; then
        echo "  ! 9x DDK headers not found under $DDKINC (set DDKROOT/DDKINC)"
        return 1
    fi
    if [ ! -f "$DDKLIB/scsiport.lib" ]; then
        echo "  ! scsiport.lib not found under $DDKLIB (set DDKLIB)"
        return 1
    fi
    return 0
}

build_io32() {
    # always reassemble: this used to skip the step when the object file was
    # already there, which silently kept a stale object after an .asm edit
    # (that is how the 16-bit `__NASMDEFSEG` segment survived the fix in
    # io32.asm and left the VxD with an object type 9x does not load)
    echo "  ASM  win9x/common/io32.asm"
    nasm -f obj -o "$BUILD/w9x-io32.obj" "$ROOT/win9x/common/io32.asm"
}

build_vxdctl() {
    # the DDB_Control_Proc trampoline every VxD in this tree links: VMM calls
    # the field as a VxD procedure (registers, plain ret, carry), not as a C
    # function - see win9x/common/vxdctl.asm
    echo "  ASM  win9x/common/vxdctl.asm"
    nasm -f obj -o "$BUILD/w9x-vxdctl.obj" "$ROOT/win9x/common/vxdctl.asm"
}

build_scsi() {
    build_io32
    echo "  CC   win9x/common/virtio32.c"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32.obj" "$ROOT/win9x/common/virtio32.c"
    echo "  CC   win9x/scsi/vscsi9x.c"
    $CC $CFLAGS -I"$DDKINC" -fo="$BUILD/w9x-vscsi9x.obj" "$ROOT/win9x/scsi/vscsi9x.c"
    echo "  CC   win9x/common/srb32.c  (the runs of an SRB's data buffer)"
    $CC $CFLAGS -I"$DDKINC" -fo="$BUILD/w9x-srb32.obj" "$ROOT/win9x/common/srb32.c"
    cat > "$BUILD/vscsi9x.lnk" <<EOF
format windows nt
name $BUILD/vscsi9x.mpd
option map=$BUILD/vscsi9x.map, nodefaultlibs, start=_DriverEntry, offset=0x10000
export DriverEntry=_DriverEntry
runtime native=4.0
file $BUILD/w9x-vscsi9x.obj
file $BUILD/w9x-srb32.obj
file $BUILD/w9x-virtio32.obj
file $BUILD/w9x-io32.obj
library $DDKLIB/scsiport.lib
EOF
    echo "  LINK vscsi9x.mpd"
    wlink @"$BUILD/vscsi9x.lnk" > "$BUILD/vscsi9x.link.log" 2>&1 || {
        cat "$BUILD/vscsi9x.link.log"; return 1; }
    # wlink names the import module SCSIPORT.dll (it renames the DDK library
    # member); IOS looks the port driver up by name, so it is corrected here
    python3 "$ROOT/tools/mpdpost.py" "$BUILD/vscsi9x.mpd"
    ls -l "$BUILD/vscsi9x.mpd"
}

build_blk() {
    # virtio-blk, translated to SCSI CDBs for SCSIPORT (the same .MPD recipe as
    # the scsi miniport - only the CDB handling differs)
    build_io32
    have_ddk || { echo "  ! needs the 9x DDK (DDKROOT)"; return 1; }
    echo "  CC   win9x/common/virtio32.c"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32b.obj" "$ROOT/win9x/common/virtio32.c"
    echo "  CC   win9x/blk/vblk9x.c"
    $CC $CFLAGS -I"$DDKINC" -fo="$BUILD/w9x-vblk9x.obj" "$ROOT/win9x/blk/vblk9x.c"
    echo "  CC   win9x/common/srb32.c  (the runs of an SRB's data buffer)"
    $CC $CFLAGS -I"$DDKINC" -fo="$BUILD/w9x-srb32.obj" "$ROOT/win9x/common/srb32.c"
    cat > "$BUILD/vblk9x.lnk" <<EOF
format windows nt
name $BUILD/vblk9x.mpd
option map=$BUILD/vblk9x.map, nodefaultlibs, start=_DriverEntry, offset=0x10000
export DriverEntry=_DriverEntry
runtime native=4.0
file $BUILD/w9x-vblk9x.obj
file $BUILD/w9x-srb32.obj
file $BUILD/w9x-virtio32b.obj
file $BUILD/w9x-io32.obj
library $DDKLIB/scsiport.lib
EOF
    echo "  LINK vblk9x.mpd"
    wlink @"$BUILD/vblk9x.lnk" > "$BUILD/vblk9x.link.log" 2>&1 || {
        cat "$BUILD/vblk9x.link.log"; return 1; }
    python3 "$ROOT/tools/mpdpost.py" "$BUILD/vblk9x.mpd"
    ls -l "$BUILD/vblk9x.mpd"
}

build_net() {
    # virtio-net as an NDIS 4.0 miniport (win9x/net/vnet9x.c).  None of this
    # needs the closed DDK: the interface header is ours (win9x/inc/ndis4x.h)
    # and the import library is generated from what the objects reference, so
    # this is also the target CI can build and check in full.
    build_io32
    echo "  CC   win9x/common/virtio32.c"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32n.obj" "$ROOT/win9x/common/virtio32.c"
    echo "  CC   win9x/common/vnet32.c"
    $CC $CFLAGS -fo="$BUILD/w9x-vnet32.obj" "$ROOT/win9x/common/vnet32.c"
    echo "  CC   win9x/net/vnet9x.c"
    $CC $CFLAGS -fo="$BUILD/w9x-vnet9x.obj" "$ROOT/win9x/net/vnet9x.c"

    # What does the driver actually call?  The import library has to define
    # exactly those symbols - the decorated (stdcall) names the compiler
    # emitted - and import them under their undecorated names, which is what
    # the wrapper resolves.  Reading them out of the objects (tools/omfsyms.py
    # subtracts everything the objects define themselves) means a typo in a
    # prototype cannot silently produce an image that will not load, and
    # anything undefined that is *not* an NDIS service is a mistake too - there
    # is no C run time in this image.
    echo "  IMPLIB build/ndis.lib"
    python3 "$ROOT/tools/omfsyms.py" "$BUILD/w9x-vnet9x.obj" \
        "$BUILD/w9x-vnet32.obj" "$BUILD/w9x-virtio32n.obj" \
        "$BUILD/w9x-io32.obj" > "$BUILD/vnet9x.undef"
    if grep -qvE '^_(Ndis|Eth)' "$BUILD/vnet9x.undef"; then
        echo "  ! these symbols are undefined and are not NDIS services:"
        grep -vE '^_(Ndis|Eth)' "$BUILD/vnet9x.undef" | sed 's/^/    /'
        return 1
    fi
    {
        echo "; generated by tools/build_win9x.sh from the objects' undefined"
        echo "; symbols (tools/omfsyms.py) - do not edit"
        echo "LIBRARY NDIS.SYS"
        echo "EXPORTS"
        sed 's/^/    /' "$BUILD/vnet9x.undef"
    } > "$BUILD/ndis9x-imports.def"
    python3 "$ROOT/tools/mkimplib.py" --def "$BUILD/ndis9x-imports.def" \
        --allow "$ROOT/win9x/net/ndis9x.def" --out "$BUILD/ndis.lib"

    cat > "$BUILD/vnet9x.lnk" <<EOF
format windows nt
name $BUILD/vnet9x.sys
option map=$BUILD/vnet9x.map, nodefaultlibs, start=_DriverEntry, offset=0x10000
export DriverEntry=_DriverEntry
runtime native=4.0
file $BUILD/w9x-vnet9x.obj
file $BUILD/w9x-vnet32.obj
file $BUILD/w9x-virtio32n.obj
file $BUILD/w9x-io32.obj
library $BUILD/ndis.lib
EOF
    echo "  LINK vnet9x.sys"
    wlink @"$BUILD/vnet9x.lnk" > "$BUILD/vnet9x.link.log" 2>&1 || {
        cat "$BUILD/vnet9x.link.log"; return 1; }
    # the import module name: wlink writes NDIS.dll (it takes the library's
    # member name and makes it a DLL, because in the PE world an import always
    # comes from one) and 9x's wrapper resolves NDIS.SYS
    python3 "$ROOT/tools/mpdpost.py" --module NDIS.SYS "$BUILD/vnet9x.sys"
    ls -l "$BUILD/vnet9x.sys"
}

build_serial() {
    # virtio-console as a VxD (win9x/serial/vserial9x.c).  Like the entropy
    # VxD it needs no import library: everything it calls is a VMM service.
    build_io32
    build_vxdctl
    echo "  ASM  win9x/common/vmmsvc.asm"
    nasm -f obj -o "$BUILD/w9x-vmmsvc.obj" "$ROOT/win9x/common/vmmsvc.asm"
    echo "  CC   win9x/common/vxdmem.c  (a block a device can be given)"
    $CC $CFLAGS -fo="$BUILD/w9x-vxdmem.obj" "$ROOT/win9x/common/vxdmem.c"
    echo "  ASM  win9x/serial/vscon9x_tick.asm"
    nasm -f obj -o "$BUILD/w9x-vscon9x-tick.obj" \
        "$ROOT/win9x/serial/vscon9x_tick.asm"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32s.obj" "$ROOT/win9x/common/virtio32.c"
    $CC $CFLAGS -fo="$BUILD/w9x-vserial32.obj" "$ROOT/win9x/common/vserial32.c"
    echo "  CC   win9x/serial/vserial9x.c  (VxD, needs no DDK)"
    $CC $CFLAGS -I"$ROOT/win9x/inc" -fo="$BUILD/w9x-vserial9x.obj" \
        "$ROOT/win9x/serial/vserial9x.c"
    echo "  LINK vscon9x.vxd"
    wlink format windows vxd static \
        name "$BUILD/vscon9x.vxd" \
        option map="$BUILD/vscon9x.map", nodefaultlibs, start=_Vscon9x_DDB \
        export Vscon9x_DDB=_Vscon9x_DDB \
        file "$BUILD/w9x-vserial9x.obj" \
        file "$BUILD/w9x-vserial32.obj" \
        file "$BUILD/w9x-virtio32s.obj" \
        file "$BUILD/w9x-vmmsvc.obj" \
        file "$BUILD/w9x-vxdmem.obj" \
        file "$BUILD/w9x-vxdctl.obj" \
        file "$BUILD/w9x-vscon9x-tick.obj" \
        file "$BUILD/w9x-io32.obj" \
        > "$BUILD/vscon9x.link.log" 2>&1 || { cat "$BUILD/vscon9x.link.log"; return 1; }
    python3 "$ROOT/tools/vxdpost.py" --fix "$BUILD/vscon9x.vxd" | tail -8
    ls -l "$BUILD/vscon9x.vxd"
}

build_input() {
    # virtio-input as a VxD (win9x/input/vinput9x.c): also VMM-only, and it
    # shares the time-out trampoline with the console VxD.
    build_io32
    build_vxdctl
    echo "  ASM  win9x/common/vmmsvc.asm"
    nasm -f obj -o "$BUILD/w9x-vmmsvc.obj" "$ROOT/win9x/common/vmmsvc.asm"
    echo "  CC   win9x/common/vxdmem.c  (a block a device can be given)"
    $CC $CFLAGS -fo="$BUILD/w9x-vxdmem.obj" "$ROOT/win9x/common/vxdmem.c"
    echo "  ASM  win9x/serial/vscon9x_tick.asm  (the shared poll trampoline)"
    nasm -f obj -o "$BUILD/w9x-vscon9x-tick.obj" \
        "$ROOT/win9x/serial/vscon9x_tick.asm"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32i.obj" "$ROOT/win9x/common/virtio32.c"
    $CC $CFLAGS -fo="$BUILD/w9x-vinput32.obj" "$ROOT/win9x/common/vinput32.c"
    echo "  CC   win9x/input/vinput9x.c  (VxD, needs no DDK)"
    $CC $CFLAGS -I"$ROOT/win9x/inc" -fo="$BUILD/w9x-vinput9x.obj" \
        "$ROOT/win9x/input/vinput9x.c"
    echo "  LINK vinput9x.vxd"
    wlink format windows vxd static \
        name "$BUILD/vinput9x.vxd" \
        option map="$BUILD/vinput9x.map", nodefaultlibs, start=_Vinput9x_DDB \
        export Vinput9x_DDB=_Vinput9x_DDB \
        file "$BUILD/w9x-vinput9x.obj" \
        file "$BUILD/w9x-vinput32.obj" \
        file "$BUILD/w9x-virtio32i.obj" \
        file "$BUILD/w9x-vmmsvc.obj" \
        file "$BUILD/w9x-vxdmem.obj" \
        file "$BUILD/w9x-vxdctl.obj" \
        file "$BUILD/w9x-vscon9x-tick.obj" \
        file "$BUILD/w9x-io32.obj" \
        > "$BUILD/vinput9x.link.log" 2>&1 || { cat "$BUILD/vinput9x.link.log"; return 1; }
    python3 "$ROOT/tools/vxdpost.py" --fix "$BUILD/vinput9x.vxd" | tail -8
    ls -l "$BUILD/vinput9x.vxd"
}

build_gpu() {
    # virtio-gpu as a VxD (win9x/gpu/vgpu9x.c over win9x/common/vgpu32.c):
    # VMM-only like the other VxDs, and it shares the time-out trampoline with
    # the console VxD (its re-present is what puts the picture back after a 9x
    # guest has drawn into the VGA window).  The 32-bit command layer includes
    # the *same* protocol header the 16-bit core does - dos/inc/vgpu_wire.h -
    # which is why this target needs that include path as well.
    build_io32
    build_vxdctl
    echo "  ASM  win9x/common/vmmsvc.asm"
    nasm -f obj -o "$BUILD/w9x-vmmsvc.obj" "$ROOT/win9x/common/vmmsvc.asm"
    echo "  CC   win9x/common/vxdmem.c  (a block a device can be given)"
    $CC $CFLAGS -fo="$BUILD/w9x-vxdmem.obj" "$ROOT/win9x/common/vxdmem.c"
    echo "  ASM  win9x/serial/vscon9x_tick.asm  (the shared poll trampoline)"
    nasm -f obj -o "$BUILD/w9x-vscon9x-tick.obj" \
        "$ROOT/win9x/serial/vscon9x_tick.asm"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32g.obj" "$ROOT/win9x/common/virtio32.c"
    echo "  CC   win9x/common/vgpu32.c"
    $CC $CFLAGS -I"$ROOT/dos/inc" -fo="$BUILD/w9x-vgpu32.obj" \
        "$ROOT/win9x/common/vgpu32.c"
    echo "  CC   win9x/gpu/vgpu9x.c  (VxD, needs no DDK)"
    $CC $CFLAGS -I"$ROOT/dos/inc" -fo="$BUILD/w9x-vgpu9x.obj" \
        "$ROOT/win9x/gpu/vgpu9x.c"
    echo "  LINK vgpu9x.vxd"
    wlink format windows vxd static \
        name "$BUILD/vgpu9x.vxd" \
        option map="$BUILD/vgpu9x.map", nodefaultlibs, start=_Vgpu9x_DDB \
        export Vgpu9x_DDB=_Vgpu9x_DDB \
        file "$BUILD/w9x-vgpu9x.obj" \
        file "$BUILD/w9x-vgpu32.obj" \
        file "$BUILD/w9x-virtio32g.obj" \
        file "$BUILD/w9x-vmmsvc.obj" \
        file "$BUILD/w9x-vxdmem.obj" \
        file "$BUILD/w9x-vxdctl.obj" \
        file "$BUILD/w9x-vscon9x-tick.obj" \
        file "$BUILD/w9x-io32.obj" \
        > "$BUILD/vgpu9x.link.log" 2>&1 || { cat "$BUILD/vgpu9x.link.log"; return 1; }
    python3 "$ROOT/tools/vxdpost.py" --fix "$BUILD/vgpu9x.vxd" | tail -8
    ls -l "$BUILD/vgpu9x.vxd"
}

build_9p() {
    # virtio-9p on 9x (win9x/9p/v9p9x.c): the *DOS* client, compiled a second
    # time.  dos/common/{v9p.c,vfs.c,vfat.c} are the 9P2000.L protocol, the
    # directory/file layer over it and the FAT16 synthesis; this target builds
    # them against the 9x transport instead of the 16-bit one, which is what
    # -fi (force-include) win9x/inc/v9p32compat.h does: that header maps
    # vdev_setup/vq_submit onto v32_setup/v32_submit and OWN_PHYS() onto a real
    # function over the driver's page-locked block.  So there is one copy of
    # the host-directory code, not one per guest.
    #
    # -DWITH_MODERN: the client drives a modern-only virtio-9p function
    # through the vdev1_* names as well (the 9x core does both transports
    # inside v32_setup, so the two arms become the same call).
    # -DV9P_BUF_FROM_CALLER: the 9P message buffers are the device's memory and
    # come out of the driver's block, not out of the client's own data.
    V9PFLAGS="$CFLAGS -DWITH_MODERN -DV9P_BUF_FROM_CALLER \
        -I$ROOT/dos/inc -fi$ROOT/win9x/inc/v9p32compat.h"

    build_io32
    build_vxdctl
    echo "  ASM  win9x/common/vmmsvc.asm"
    nasm -f obj -o "$BUILD/w9x-vmmsvc.obj" "$ROOT/win9x/common/vmmsvc.asm"
    echo "  CC   win9x/common/vxdmem.c  (a block a device can be given)"
    $CC $CFLAGS -fo="$BUILD/w9x-vxdmem.obj" "$ROOT/win9x/common/vxdmem.c"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio329.obj" "$ROOT/win9x/common/virtio32.c"
    echo "  CC   win9x/common/doscompat32.c  (dbg_*, ci_eq, OWN_PHYS)"
    $CC $CFLAGS -fo="$BUILD/w9x-doscompat32.obj" \
        "$ROOT/win9x/common/doscompat32.c"
    echo "  CC   dos/common/v9p.c     (force-included v9p32compat.h)"
    $CC $V9PFLAGS -fo="$BUILD/w9x-v9p.obj" "$ROOT/dos/common/v9p.c"
    echo "  CC   dos/common/vfs.c"
    $CC $V9PFLAGS -fo="$BUILD/w9x-vfs.obj" "$ROOT/dos/common/vfs.c"
    echo "  CC   dos/common/vfat.c"
    $CC $V9PFLAGS -fo="$BUILD/w9x-vfat.obj" "$ROOT/dos/common/vfat.c"
    echo "  CC   win9x/9p/v9p9x.c  (VxD, needs no DDK)"
    $CC $CFLAGS -I"$ROOT/dos/inc" -fo="$BUILD/w9x-v9p9x.obj" \
        "$ROOT/win9x/9p/v9p9x.c"
    echo "  LINK v9p9x.vxd"
    wlink format windows vxd static \
        name "$BUILD/v9p9x.vxd" \
        option map="$BUILD/v9p9x.map", nodefaultlibs, start=_V9p9x_DDB \
        export V9p9x_DDB=_V9p9x_DDB \
        file "$BUILD/w9x-v9p9x.obj" \
        file "$BUILD/w9x-v9p.obj" \
        file "$BUILD/w9x-vfs.obj" \
        file "$BUILD/w9x-vfat.obj" \
        file "$BUILD/w9x-doscompat32.obj" \
        file "$BUILD/w9x-virtio329.obj" \
        file "$BUILD/w9x-vmmsvc.obj" \
        file "$BUILD/w9x-vxdmem.obj" \
        file "$BUILD/w9x-vxdctl.obj" \
        file "$BUILD/w9x-io32.obj" \
        > "$BUILD/v9p9x.link.log" 2>&1 || { cat "$BUILD/v9p9x.link.log"; return 1; }
    python3 "$ROOT/tools/vxdpost.py" --fix "$BUILD/v9p9x.vxd" | tail -8
    ls -l "$BUILD/v9p9x.vxd"
}

build_minivxd() {
    # the smallest VxD in the tree: a DDB, the control trampoline and one
    # COM1 line.  The load experiments use it to ask whether 9x loads a
    # wlink-built VxD at all, separately from what the driver contains.
    build_io32
    build_vxdctl
    echo "  CC   win9x/test/minivxd2.c"
    $CC $CFLAGS -I"$ROOT/win9x/inc" -fo="$BUILD/w9x-minivxd2.obj" \
        "$ROOT/win9x/test/minivxd2.c"
    echo "  LINK minivxd2.vxd"
    wlink format windows vxd static \
        name "$BUILD/minivxd2.vxd" \
        option map="$BUILD/minivxd2.map", nodefaultlibs, start=_Minivxd2_DDB \
        export Minivxd2_DDB=_Minivxd2_DDB \
        file "$BUILD/w9x-minivxd2.obj" \
        file "$BUILD/w9x-vxdctl.obj" \
        file "$BUILD/w9x-io32.obj" \
        > "$BUILD/minivxd2.link.log" 2>&1 || { cat "$BUILD/minivxd2.link.log"; return 1; }
    python3 "$ROOT/tools/vxdpost.py" --fix "$BUILD/minivxd2.vxd" | tail -8
    ls -l "$BUILD/minivxd2.vxd"
}

build_rng() {
    # The entropy VxD needs no imports at all (it calls VMM only, device id 1),
    # so it can be a good old LE VxD built with wlink.
    build_io32
    build_vxdctl
    echo "  ASM  win9x/common/vmmsvc.asm"
    nasm -f obj -o "$BUILD/w9x-vmmsvc.obj" "$ROOT/win9x/common/vmmsvc.asm"
    echo "  CC   win9x/common/vxdmem.c  (a block a device can be given)"
    $CC $CFLAGS -fo="$BUILD/w9x-vxdmem.obj" "$ROOT/win9x/common/vxdmem.c"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32.obj" "$ROOT/win9x/common/virtio32.c"
    echo "  CC   win9x/rng/vrng9x.c  (entropy VxD, needs no DDK)"
    $CC $CFLAGS -I"$ROOT/win9x/inc" -fo="$BUILD/w9x-vrng9x.obj" "$ROOT/win9x/rng/vrng9x.c"
    # A *static* VxD (SYSTEM.INI names it), and the LE entry point points at
    # the Device Descriptor Block: that is the convention VXDLDR follows - it
    # reads the entry point and expects a DDB there, links it into VMM's DDB
    # chain and then calls DDB_Control_Proc with SYS_DEVICE_INIT.  Pointing the
    # entry point at a function instead makes 9x report the file as damaged
    # ("A device file that is specified in the SYSTEM.INI file is damaged").
    echo "  LINK vrng9x.vxd"
    wlink format windows vxd static \
        name "$BUILD/vrng9x.vxd" \
        option map="$BUILD/vrng9x.map", nodefaultlibs, start=_Vrng9x_DDB \
        export Vrng9x_DDB=_Vrng9x_DDB \
        file "$BUILD/w9x-vrng9x.obj" \
        file "$BUILD/w9x-virtio32.obj" \
        file "$BUILD/w9x-vmmsvc.obj" \
        file "$BUILD/w9x-vxdmem.obj" \
        file "$BUILD/w9x-vxdctl.obj" \
        file "$BUILD/w9x-io32.obj" \
        > "$BUILD/vrng9x.link.log" 2>&1 || { cat "$BUILD/vrng9x.link.log"; return 1; }
    python3 "$ROOT/tools/vxdpost.py" --fix "$BUILD/vrng9x.vxd" | tail -8
    ls -l "$BUILD/vrng9x.vxd"
}

what=${1:-all}
echo "=== virtio9x Win9x build (watcom $WATCOM, ddk $DDKROOT) ==="
case "$what" in
scsi)
    have_ddk || { echo "  skipping: no DDK"; exit 1; }
    build_scsi
    ;;
blk)
    have_ddk || { echo "  skipping: no DDK"; exit 1; }
    build_blk
    ;;
net)
    build_net
    ;;
serial)
    build_serial
    ;;
input)
    build_input
    ;;
rng)
    [ -f "$ROOT/win9x/rng/vrng9x.c" ] || { echo "  ! win9x/rng/vrng9x.c not written yet"; exit 1; }
    build_rng
    ;;
gpu)
    build_gpu
    ;;
9p)
    build_9p
    ;;
minivxd)
    build_minivxd
    ;;
all)
    have_ddk && build_scsi || true
    have_ddk && build_blk || true
    build_net
    build_serial
    build_input
    [ -f "$ROOT/win9x/rng/vrng9x.c" ] && build_rng || true
    build_gpu
    build_9p
    ;;
*)
    echo "usage: $0 [all|scsi|blk|net|serial|input|rng|gpu|9p|minivxd]"; exit 2;;
esac
echo "=== done ==="
