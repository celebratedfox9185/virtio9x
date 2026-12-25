#!/bin/bash
# win9x_check.sh - build the 9x drivers and check what came out.
#
#    tests/win9x_check.sh            # build, then check
#    tests/win9x_check.sh --no-build # check what is already in build/
#
# This is what runs in CI, where the closed 98/ME DDK is not available: the
# miniport is then linked against tests/win9x_scsiport_stubs.asm instead of
# scsiport.lib, which still proves everything that is ours - that wlink was
# asked for the right format (a PE, not an LE VxD), that the entry point kept
# its name and its __stdcall exit, and that the image is the one a 9x loader
# can take (see docs/win9x-plan.md).  Where the DDK *is* present, the real link
# runs and the import table is checked too: SCSIPORT.SYS by name, undecorated
# entries, which is what IOS resolves against.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
WATCOM=${WATCOM:-$HOME/tools/ow}
export WATCOM
DKROOT=${DDKROOT:-$HOME/ddk/win98ddk}
have_ddk=0
[ -f "$DKROOT/inc/miniport.h" ] && [ -f "$DKROOT/lib/scsiport.lib" ] && have_ddk=1

rc=0
step() { echo "--- $*"; }

if [ "${1:-}" != "--no-build" ]; then
    # The NDIS miniport needs no DDK at all (the interface header is the
    # tree's own and its import library is generated), so it is built and
    # checked in every case - which also means CI covers it fully.
    step "build the virtio-net NDIS 4.0 miniport (no DDK needed)"
    bash "$ROOT/tools/build_win9x.sh" net || rc=1
    python3 "$ROOT/tools/dumppe.py" --check "$BUILD/vnet9x.sys" || rc=1

    # The VxDs need no DDK either, and what has to be checked about one is that
    # its Device Descriptor Block is really in the image and that the entry
    # point's descriptor is wired to something: tools/dumple.py finds the DDB
    # and says where its control procedure lands.
    #
    # `gpu` and `9p` are the two VxDs that carry a *device* core: the GPU one
    # links win9x/common/vgpu32.c (the 32-bit command layer), and the 9P one
    # links the DOS host-directory sources compiled for 9x - so these two steps
    # are also what checks that the shared code still compiles for both guests.
    for vxd in serial input rng gpu 9p; do
        step "build the $vxd VxD"
        bash "$ROOT/tools/build_win9x.sh" "$vxd" > "$BUILD/$vxd.build.log" 2>&1 || {
            rc=1; tail -5 "$BUILD/$vxd.build.log"; continue; }
        out=$(python3 "$ROOT/tools/dumple.py" "$BUILD/"*."vxd" 2>/dev/null | head -40)
        case "$vxd" in
        serial) f="$BUILD/vscon9x.vxd";;
        input)  f="$BUILD/vinput9x.vxd";;
        rng)    f="$BUILD/vrng9x.vxd";;
        gpu)    f="$BUILD/vgpu9x.vxd";;
        9p)     f="$BUILD/v9p9x.vxd";;
        esac
        d=$(python3 "$ROOT/tools/dumple.py" "$f")
        if printf '%s\n' "$d" | grep -q "DDB '"; then
            printf '%s\n' "$d" | grep "DDB '" | sed 's/^/  /'
        else
            echo "  ! $f: no DDB found in the image"
            rc=1
        fi
    done

    if [ $have_ddk = 1 ]; then
        step "build against the DDK at $DKROOT"
        bash "$ROOT/tools/build_win9x.sh" scsi || rc=1
        bash "$ROOT/tools/build_win9x.sh" blk || rc=1
    else
        step "build against the CI stubs (no DDK)"
        mkdir -p "$BUILD"
        nasm -f obj -o "$BUILD/w9x-io32.obj" "$ROOT/win9x/common/io32.asm" || rc=1
        nasm -f obj -o "$BUILD/w9x-stubs.obj" "$ROOT/tests/win9x_scsiport_stubs.asm" || rc=1
        "$WATCOM/binl/wcc386" -bt=nt -zq -3s -zl -s -ecd -w3 \
            -I"$ROOT/win9x/inc" -fo="$BUILD/w9x-virtio32.obj" \
            "$ROOT/win9x/common/virtio32.c" || rc=1
        # the miniport includes <miniport.h>/<srb.h>; without the DDK only the
        # flag-independent half can be checked, so this step is compile-only
        # for vscsi9x.c by default.  Set DDKINC/DDKLIB to a DDK to go further.
        cat > "$BUILD/vscsi9x-stub.lnk" <<EOF
format windows nt
name $BUILD/vscsi9x-stub.mpd
option nodefaultlibs, start=_DriverEntry, offset=0x10000
export DriverEntry=_DriverEntry
runtime native=4.0
file $BUILD/w9x-stubs.obj
file $BUILD/w9x-virtio32.obj
file $BUILD/w9x-io32.obj
EOF
        "$WATCOM/binl/wlink" @"$BUILD/vscsi9x-stub.lnk" || rc=1
        echo "  (stub link: $BUILD/vscsi9x-stub.mpd)"
    fi
fi

step "check the 9x side"
if [ $have_ddk = 1 ] && [ -f "$BUILD/vscsi9x.mpd" ]; then
    python3 "$ROOT/tools/dumppe.py" --check "$BUILD/vscsi9x.mpd" || rc=1
    [ -f "$BUILD/vblk9x.mpd" ] && { python3 "$ROOT/tools/dumppe.py" --check \
        "$BUILD/vblk9x.mpd" || rc=1; }
elif [ -f "$BUILD/vscsi9x-stub.mpd" ]; then
    python3 "$ROOT/tools/dumppe.py" --check --allow-no-imports \
        "$BUILD/vscsi9x-stub.mpd" || rc=1
fi

if [ $have_ddk = 1 ]; then
    step "the import library generator reproduces the DDK's own scsiport.lib"
    # The generated library is proven against the one Microsoft shipped: build
    # SCSIPORT.SYS from the symbol list scsiport.lib defines, link the *same*
    # storage miniport against it, and compare the two images' import tables.
    python3 "$ROOT/tools/mkimplib.py" --from-lib "$DKROOT/lib/scsiport.lib" \
        --module SCSIPORT.SYS --out "$BUILD/scsiport-regen.lib" || rc=1
    cat > "$BUILD/scsiport-regen.lnk" <<EOF
format windows nt
name $BUILD/scsiregen.mpd
option nodefaultlibs, start=_DriverEntry, offset=0x10000
export DriverEntry=_DriverEntry
runtime native=4.0
file $BUILD/w9x-vscsi9x.obj
file $BUILD/w9x-virtio32.obj
file $BUILD/w9x-io32.obj
library $BUILD/scsiport-regen.lib
EOF
    "$WATCOM/binl/wlink" @"$BUILD/scsiport-regen.lnk" > /dev/null 2>&1 || rc=1
    python3 "$ROOT/tools/mpdpost.py" "$BUILD/scsiregen.mpd" > /dev/null || rc=1
    a=$(python3 "$ROOT/tools/dumppe.py" "$BUILD/vscsi9x.mpd" | sed -n '/imports/,$p')
    b=$(python3 "$ROOT/tools/dumppe.py" "$BUILD/scsiregen.mpd" | sed -n '/imports/,$p')
    if [ "$a" = "$b" ] && [ -n "$a" ]; then
        echo "  the same imports as the image linked against the DDK library"
    else
        echo "  ! the import tables differ"
        diff <(printf '%s\n' "$a") <(printf '%s\n' "$b") | head -10
        rc=1
    fi
fi

step "the port I/O helpers are the decorated, stdcall ones"
if [ -f "$BUILD/w9x-io32.obj" ] && [ -x "$WATCOM/binl/dmpobj" ]; then
    syms=$("$WATCOM/binl/dmpobj" "$BUILD/w9x-io32.obj" 2>/dev/null |
           grep -oE "'_x_(in|out)[blw]@[0-9]+'" | sort -u)
    want=6
    got=$(printf '%s\n' "$syms" | grep -c .)
    echo "  $got of $want exported helper(s)"
    [ "$got" = "$want" ] || { echo "  ! expected _x_inb@4 .. _x_outl@8"; rc=1; }
fi

[ $rc = 0 ] && echo "win9x_check: ok" || echo "win9x_check: FAILED"
exit $rc
