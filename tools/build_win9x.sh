#!/bin/bash
# build_win9x.sh - build the Windows 9x drivers (VxD / SCSI miniport).
#
#   tools/build_win9x.sh            # build everything
#   tools/build_win9x.sh scsi       # only the virtio-scsi miniport
#   tools/build_win9x.sh rng        # only the entropy VxD
#
# Needs OpenWatcom (WATCOM env var or ~/tools/ow) and the Windows 9x DDK
# headers + scsiport.lib.  The DDK is not redistributable, so it is not in
# this tree: point DDKROOT at an unpacked 9x DDK (the "Windows 98 DDK" CD, for
# instance) or set DDKINC/DDKLIB directly.
#
#   DDKROOT=~/ddk/win98ddk        (expects $DDKROOT/inc and $DDKROOT/lib)
#
# We compile with OpenWatcom's 32-bit Windows target (COFF objects, flat
# 32-bit, no C run-time) and link with "format windows vxd dynamic", which is
# the LE that VMM / SCSIPORT.PDR load.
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

CFLAGS="-bt=nt -zq -3s -bd -zl -ecc -w3 -I$ROOT/win9x/inc -I$ROOT/win9x/common"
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

build_scsi() {
    echo "  CC   win9x/common/virtio32.c"
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32.obj" "$ROOT/win9x/common/virtio32.c"
    echo "  CC   win9x/scsi/vscsi9x.c"
    $CC $CFLAGS -I"$DDKINC" -fo="$BUILD/w9x-vscsi9x.obj" "$ROOT/win9x/scsi/vscsi9x.c"
    echo "  LINK vscsi9x.mpd"
    wlink format windows vxd dynamic \
        name "$BUILD/vscsi9x.mpd" \
        option map="$BUILD/vscsi9x.map", nodefaultlibs \
        export DriverEntry \
        file "$BUILD/w9x-vscsi9x.obj" \
        file "$BUILD/w9x-virtio32.obj" \
        library "$DDKLIB/scsiport.lib" \
        > "$BUILD/vscsi9x.link.log" 2>&1 || { cat "$BUILD/vscsi9x.link.log"; return 1; }
    ls -l "$BUILD/vscsi9x.mpd"
}

build_rng() {
    echo "  CC   win9x/rng/vrng9x.c  (entropy VxD, needs no DDK)"
    $CC $CFLAGS -fo="$BUILD/w9x-vrng9x.obj" "$ROOT/win9x/rng/vrng9x.c"
    echo "  LINK vrng9x.vxd"
    wlink format windows vxd dynamic \
        name "$BUILD/vrng9x.vxd" \
        option map="$BUILD/vrng9x.map", nodefaultlibs \
        export DriverEntry \
        file "$BUILD/w9x-vrng9x.obj" \
        file "$BUILD/w9x-virtio32.obj" \
        > "$BUILD/vrng9x.link.log" 2>&1 || { cat "$BUILD/vrng9x.link.log"; return 1; }
    ls -l "$BUILD/vrng9x.vxd"
}

what=${1:-all}
echo "=== virtio9x Win9x build (watcom $WATCOM, ddk $DDKROOT) ==="
case "$what" in
scsi)
    have_ddk || { echo "  skipping: no DDK"; exit 1; }
    build_scsi
    ;;
rng)
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32.obj" "$ROOT/win9x/common/virtio32.c"
    build_rng
    ;;
all)
    have_ddk && build_scsi || true
    $CC $CFLAGS -fo="$BUILD/w9x-virtio32.obj" "$ROOT/win9x/common/virtio32.c"
    [ -f "$ROOT/win9x/rng/vrng9x.c" ] && build_rng || true
    ;;
*)
    echo "usage: $0 [all|scsi|rng]"; exit 2;;
esac
echo "=== done ==="
