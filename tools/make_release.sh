#!/bin/bash
# make_release.sh - pack the built drivers into the archives a user downloads.
#
#   tools/make_release.sh              # both guests, into build/release/
#   tools/make_release.sh dos          # only the 16-bit side
#   tools/make_release.sh win9x        # only the 32-bit side
#   tools/make_release.sh upload       # attach what is there to a Forgejo release
#
# Every side produces two archives with the same content - a `tar.zst` (small,
# what a Linux or scripted download wants) and a `zip` (what a DOS or 9x user
# can actually unpack, since neither of those systems has tar or zstd):
#
#   build/release/virtio9x-dos-<version>.tar.zst
#   build/release/virtio9x-dos-<version>.zip
#   build/release/virtio9x-win9x-<version>.tar.zst
#   build/release/virtio9x-win9x-<version>.zip
#   build/release/SHA256SUMS
#
# Both archives contain one top-level directory (`virtio9x-dos-<version>/`), so
# unpacking one into a scratch directory does not scatter files into it.  Inside
# there is MANIFEST.txt (what this is, every file with its size and hash, the
# CONFIG.SYS / SYSTEM.INI lines the drivers want) and the documentation the
# driver pack is written as (README.md, STATUS.md, docs/).
#
# Three things this script is deliberate about:
#
#   * **An explicit file list, never `build/*`.**  build/ also holds the 700 MB
#     9x test image, the FreeDOS boot floppies and every intermediate object of
#     every run; a release that packaged a glob would be a hundred megabytes of
#     someone else's test leftovers.  A file that is *missing* from the list is
#     reported as MISSING and, unless ALLOW_PARTIAL=1, fails the run - a bundle
#     that silently lacks a driver is worse than no bundle.
#   * **Reproducible archives.**  Fixed timestamps, sorted names, no uid/gid,
#     so building the same commit twice gives byte-identical files.  That is
#     what makes "did the artifact change?" a comparison instead of a date.
#   * **DOS names in upper case.**  The build writes `vblk.sys`; what belongs on
#     a DOS floppy is `VBLK.SYS`, and the documentation already calls it that.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
OUT=${OUT:-$BUILD/release}

# Everything dated (the media's entries, the manifest's "built" line) is dated
# from the commit rather than from the clock, so two builds of one commit give
# byte-identical files.  SOURCE_DATE_EPOCH is the reproducible-builds name for
# it and mtools honours it too, so the floppy is as reproducible as the tar.
if [ -z "${SOURCE_DATE_EPOCH:-}" ] && command -v git > /dev/null; then
    SOURCE_DATE_EPOCH=$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || true)
fi
export SOURCE_DATE_EPOCH
STAGE="$OUT/.stage"
ALLOW_PARTIAL=${ALLOW_PARTIAL:-0}
# 2000-01-01 00:00:00 UTC: any fixed date works, it only has to be one
FIXED_STAMP=200001010000.00

what=${1:-all}

# ------------------------------------------------------------------ helpers --
have() { command -v "$1" > /dev/null; }

version() {
    local v=""
    if have git; then
        v=$(git -C "$ROOT" describe --tags --always --dirty 2>/dev/null || true)
    fi
    [ -n "$v" ] || v="nogit"
    # filename safe: a tag may carry a slash or a space
    printf '%s' "$v" | tr -c 'A-Za-z0-9._-' '-'
}

# copy_one <src> <dest-dir> <dest-name> <required>
#   Prints a line for the manifest and counts what is missing.
copied=""
missing=""
rc_media=0
copy_one() {
    local src="$1" dir="$2" name="$3" req="$4"

    if [ ! -f "$src" ]; then
        if [ "$req" = 1 ]; then
            missing="$missing $name"
        else
            copied="$copied$(printf '%-16s %s\n' "$name" "(not built in this run)")"$'\n'
        fi
        return 0
    fi
    mkdir -p "$dir"
    cp -p "$src" "$dir/$name"
    copied="$copied$(printf '%-16s %8d bytes\n' "$name" "$(stat -c%s "$src")")"$'\n'
}

# ------------------------------------------------------------------- lists ---
# The DOS side: one .SYS per device driver, the tools that exercise them, and
# the two resident TSRs (VGPU.EXE is a VBE provider, VMOUSE.EXE an INT 33h
# driver).  The names are the ones the documentation uses.
dos_files() {
    local d="$1"
    # drivers (a device header, loaded from CONFIG.SYS)
    copy_one "$BUILD/vblk.sys"     "$d" VBLK.SYS     1
    copy_one "$BUILD/vscsi.sys"    "$d" VSCSI.SYS    1
    copy_one "$BUILD/vrng.sys"     "$d" VRNG.SYS     1
    copy_one "$BUILD/vserial.sys"  "$d" VIRTCON.SYS  1
    copy_one "$BUILD/vnet.sys"     "$d" VNET.SYS     1
    copy_one "$BUILD/v9pfat.sys"   "$d" V9PFAT.SYS   1
    copy_one "$BUILD/i13tst.sys"   "$d" I13TST.SYS   0
    # resident programs
    copy_one "$BUILD/vgpu.exe"     "$d" VGPU.EXE     1
    copy_one "$BUILD/vmouse.exe"   "$d" VMOUSE.EXE   1
    # tools
    copy_one "$BUILD/vprobe.exe"   "$d" VPROBE.EXE   1
    copy_one "$BUILD/vdir.exe"     "$d" VDIR.EXE     1
    copy_one "$BUILD/vmap.exe"     "$d" VMAP.EXE     1
    copy_one "$BUILD/serout.exe"   "$d" SEROUT.EXE   1
    copy_one "$BUILD/rngtest.exe"  "$d" RNGTEST.EXE  1
    copy_one "$BUILD/vsertest.exe" "$d" VSERTEST.EXE 1
    copy_one "$BUILD/i13read.exe"  "$d" I13READ.EXE  1
    copy_one "$BUILD/vnettest.exe" "$d" VNETTEST.EXE 1
    copy_one "$BUILD/pkttest.exe"  "$d" PKTTEST.EXE  1
    copy_one "$BUILD/v9ptest.exe"  "$d" V9PTEST.EXE  1
    copy_one "$BUILD/vfattest.exe" "$d" VFATTEST.EXE 1
    copy_one "$BUILD/flatest.exe"  "$d" FLATEST.EXE  1
    copy_one "$BUILD/e820test.exe" "$d" E820TEST.EXE 1
    copy_one "$BUILD/vgputest.exe" "$d" VGPUTEST.EXE 1
    copy_one "$BUILD/vinput.exe"   "$d" VINPUT.EXE   1
    copy_one "$BUILD/mousetest.exe" "$d" MOUSTEST.EXE 1
}

# The 9x side: five VxDs, the three storage/network drivers the system loads
# through its own registry (a PE miniport and an NDIS miniport, with their
# .INF), and the install files.
win9x_files() {
    local d="$1"
    # VxDs (VMM-only, loaded by the registry's Services\VxD key)
    copy_one "$BUILD/vscon9x.vxd"  "$d" VSCON9X.VXD   1
    copy_one "$BUILD/vinput9x.vxd" "$d" VINPUT9X.VXD  1
    copy_one "$BUILD/vgpu9x.vxd"   "$d" VGPU9X.VXD    1
    copy_one "$BUILD/v9p9x.vxd"    "$d" V9P9X.VXD     1
    copy_one "$BUILD/vrng9x.vxd"   "$d" VRNG9X.VXD    1
    # SCSIPORT miniports (PE32, need the closed 98/ME DDK to link)
    copy_one "$BUILD/vscsi9x.mpd"  "$d" VSCSI9X.MPD   0
    copy_one "$BUILD/vblk9x.mpd"   "$d" VBLK9X.MPD    0
    # NDIS 4.0 miniport (no DDK needed: own header, generated import library)
    copy_one "$BUILD/vnet9x.sys"   "$d" VNET9X.SYS    1
    # the install files, straight from the tree (they are not build output)
    copy_one "$ROOT/win9x/blk/vblk9x.inf"   "$d" VBLK9X.INF   0
    copy_one "$ROOT/win9x/scsi/vscsi9x.inf" "$d" VSCSI9X.INF  0
    copy_one "$ROOT/win9x/net/vnet9x.inf"   "$d" VNET9X.INF   0
    # the setup-time driver disk: 98's setup reads exactly this name, and it
    # is the only way in for the controller the machine boots from (see the
    # head of win9x/oemsetup/oemsetup.inf)
    copy_one "$ROOT/win9x/oemsetup/oemsetup.inf" "$d" OEMSETUP.INF 0
}

# The manifest names the time it was built, which would make two builds of one
# commit differ - so the time comes from the commit (or from SOURCE_DATE_EPOCH,
# the reproducible-builds variable) rather than from the clock.
build_time() {
    local ts=""

    if [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
        ts=$SOURCE_DATE_EPOCH
    elif have git; then
        ts=$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || true)
    fi
    if [ -n "$ts" ]; then
        date -u -d "@$ts" '+%Y-%m-%d %H:%M:%S UTC'
    else
        date -u '+%Y-%m-%d %H:%M:%S UTC'
    fi
}

# ------------------------------------------------------------------ manifest -
# MANIFEST.txt is what a person reads after unpacking, so it carries the
# install lines for this guest as well as the file list.
manifest() {
    local d="$1" side="$2" ver="$3"

    {
        echo "virtio9x - virtio guest drivers for DOS and Windows 9x"
        echo "side:    $side"
        echo "version: $ver"
        echo "built:   $(build_time)"
        if have git; then
            echo "commit:  $(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
        fi
        echo "names:   the build writes lower-case file names and this archive"
        echo "         uses the names the documentation does (build/vserial.sys"
        echo "         is VIRTCON.SYS here, which is what dos/serial/vserial_drv.c"
        echo "         calls it); the device name inside a driver is unchanged"
        echo
        echo "files"
        echo "-----"
        printf '%s' "$copied"
        if [ -n "$missing" ]; then
            echo
            echo "NOT IN THIS ARCHIVE:$missing"
            echo "  (built by tools/build_win9x.sh with the closed 98/ME DDK;"
            echo "   see docs/RUNBOOK.md section 3)"
        fi
        echo
        echo "checksums"
        echo "---------"
        ( cd "$d" && find . -type f ! -name MANIFEST.txt ! -name SHA256SUMS \
              | sort | xargs sha256sum )
        echo
        echo "media beside this archive (not inside it)"
        echo "---------------------------------------"
        echo "  $(basename "$d")-floppy.img    a 1.44 MB floppy image"
        echo "      attach it to a VM (qemu -fda) or write it to a real floppy."
        if [ "$side" = dos ]; then
            echo "      It BOOTS: FreeDOS plus the drivers on one floppy - the"
            echo "      FDCONFIG.SYS on it loads them all except VIRTCON.SYS"
            echo "      (see the note in that file)."
        else
            echo "      9x cannot boot from a floppy, so this one only carries"
            echo "      the files - copy them out of the guest."
        fi
        echo "  $(basename "$d").iso           an ISO-9660 CD image"
        if [ "$side" = dos ]; then
            echo "      Also BOOTS (El Torito: the floppy above is the boot"
            echo "      image).  Has everything the floppy has, plus docs/."
        else
            echo "      Everything the floppy has, plus docs/ (unpacked from"
            echo "      the tar/zip and burned, or just attached as a CD-ROM)."
        fi
        echo
        case "$side" in
        dos)
            cat <<'EOF'
install (DOS)
-------------
A driver is a line in CONFIG.SYS, a resident program a line in AUTOEXEC.BAT:

    DEVICE=VBLK.SYS            virtio-blk disks as DOS drives (INT 13h + BPB)
    DEVICE=VSCSI.SYS           virtio-scsi targets the same way
    DEVICE=VIRTCON.SYS         virtio-console as the VIRTCON$ byte pipe
    DEVICE=VRNG.SYS            virtio-rng as VRNG$ (a character device)
    DEVICE=VNET.SYS            virtio-net as a Crynwr packet driver (INT 60h)
    DEVICE=V9PFAT.SYS          a host directory (virtio-9p) as a drive letter
    DEVICE=VBLK.SYS /I13       also hook INT 13h (the default is DOS block
                               devices only; /I13 is what FDISK/SYS want)

    VGPU.EXE                   resident VBE provider on INT 10h (virtio-gpu)
    VMOUSE.EXE                 resident INT 33h mouse driver (virtio-input)

The tools are the tests: VPROBE reports which devices are there, VDIR lists a
drive, PKTTEST sends and receives a frame, RNGTEST reads the entropy device,
VGPUTEST drives the VBE provider.  SEROUT.EXE prints a line to COM1, which is
how every automated test reports its result.

Notes: a DOS driver image must stay below 64K, and the pack's VBLK.SYS is at
65 421 of 65 536 bytes.  The DOS side needs no EMM386 and registers no
interrupt: every request completes before the entry point returns.
EOF
            ;;
        win9x)
            cat <<'EOF'
install (Windows 9x)
--------------------
The VxDs are static drivers: copy them into \WINDOWS\SYSTEM and name them under

    HKEY_LOCAL_MACHINE\System\CurrentControlSet\Services\VxD\<NAME>
        StaticVxD = "<NAME>.VXD"
        Start     = 00

Do *not* also add a [386Enh] `device=` line in SYSTEM.INI: 98 loads a VxD named
in both places TWICE (two SYS_DEVICE_INITs, two sets of rings, and the second
instance takes the device away from the first - docs/win9x-vxd-load.md).

    VSCON9X.VXD                virtio-console, both directions, no client needed
    VINPUT9X.VXD               virtio-input (mouse/keyboard events)
    VGPU9X.VXD                 virtio-gpu: the device half of a display driver
    V9P9X.VXD                  virtio-9p: a host directory, read through it
    VRNG9X.VXD                 virtio-rng

The two storage miniports are SCSIPORT drivers (a PE32 image, not a VxD).
They belong in \WINDOWS\SYSTEM\IOSUBSYS, and there are two ways in - both write
the same two values:

  * while 98's setup is running: give it this disk when it asks for a driver for
    the hard disk controller.  Setup reads OEMSETUP.INF and nothing else:

        OEMSETUP.INF              the setup form of both storage miniports

  * from Windows: Add New Hardware / Device Manager -> Update Driver -> this
    disk, or the class node by hand:

    HKEY_LOCAL_MACHINE\System\CurrentControlSet\Services\Class\SCSIAdapter\<n>
        DevLoader  = "*IOS"
        PortDriver = "VSCSI9X.MPD"

    VSCSI9X.MPD / VSCSI9X.INF  virtio-scsi as a 9x SCSI miniport
    VBLK9X.MPD  / VBLK9X.INF   virtio-blk as a 9x SCSI miniport
    VNET9X.SYS  / VNET9X.INF   virtio-net as an NDIS 4.0 miniport

The class is SCSIAdapter, not SCSI: that is the key 9x resolves (the DDK's
REGSTR_KEY_SCSI_CLASS) and what every storage INF on the 98 SE CD declares.
EOF
            ;;
        esac
    } > "$d/MANIFEST.txt"
}

# ------------------------------------------------------------------ packing --
# make_archive <side> <ver>
make_archive() {
    local side="$1" ver="$2"
    local name="virtio9x-$side-$ver"
    local d="$STAGE/$name"

    # per side: these two accumulate in copy_one() and a manifest that listed
    # the *other* guest's files (or its "not in this archive" notes) would be
    # worse than no manifest at all
    copied=""
    missing=""

    rm -rf "$STAGE"
    mkdir -p "$d"

    case "$side" in
    dos)   dos_files "$d" ;;
    win9x) win9x_files "$d" ;;
    esac

    # the documentation travels with the drivers: the pack is written as
    # evidence, and the pages are the manual
    mkdir -p "$d/docs"
    for f in "$ROOT/README.md" "$ROOT/STATUS.md"; do
        [ -f "$f" ] && cp -p "$f" "$d/$(basename "$f")"
    done
    for f in "$ROOT"/docs/*.md; do
        [ -f "$f" ] && cp -p "$f" "$d/docs/$(basename "$f")"
    done

    manifest "$d" "$side" "$ver"

    # one fixed timestamp for every entry, so two builds of one commit produce
    # the same bytes (see the header)
    find "$STAGE" -exec touch -h -t "$FIXED_STAMP" {} +

    if [ -n "$missing" ] && [ "$ALLOW_PARTIAL" != 1 ]; then
        echo "  ! not packaging $side: missing$missing"
        echo "    (build the tree first: tools/build_dos.sh all,"
        echo "     tools/build_win9x.sh all; ALLOW_PARTIAL=1 packages anyway)"
        rm -rf "$STAGE"
        return 1
    fi

    mkdir -p "$OUT"
    ( cd "$STAGE" && tar --sort=name --owner=0 --group=0 --numeric-owner \
          --mtime="@946684800" -cf - "$name" ) \
        | zstd -19 -T1 -q -f -o "$OUT/$name.tar.zst"
    rm -f "$OUT/$name.zip"
    ( cd "$STAGE" && zip -X -9 -r -q "$OUT/$name.zip" "$name" )

    echo "  $side: $OUT/$name.tar.zst ($(stat -c%s "$OUT/$name.tar.zst") bytes)"
    echo "  $side: $OUT/$name.zip ($(stat -c%s "$OUT/$name.zip") bytes)"

    # The media, built from the same staged tree the archives were packed
    # from (`$d`, still here), so a floppy and a CD cannot drift from the
    # archive: a machine that has neither tar nor zstd needs one of these to
    # get the drivers at all.  tools/mkmedia.py does the work; the DOS floppy
    # is bootable and the DOS CD uses it as its El Torito boot image.
    media_img="$OUT/$name-floppy.img"
    media_iso="$OUT/$name.iso"
    rm -f "$media_img" "$media_iso"
    mkmedia floppy "$side" "$d" "$media_img" "$ver" || rc_media=1
    if [ "$side" = dos ]; then
        mkmedia iso "$side" "$d" "$media_iso" "$ver" "$media_img" || rc_media=1
    else
        mkmedia iso "$side" "$d" "$media_iso" "$ver" "" || rc_media=1
    fi

    if [ -n "$missing" ]; then
        echo "  $side: NOT IN THE ARCHIVE:$missing"
    fi
    rm -rf "$STAGE"
    return 0
}

# ------------------------------------------------------------------- upload --
# Attach what is in build/release to a release on the Forgejo instance this
# checkout came from.  Only useful from CI (and only on a tag): it needs
#
#   FORGEJO_API    e.g. https://gitea.example/api/v1/repos/owner/repo
#   FORGEJO_TOKEN  a token with write access to the repository
#   FORGEJO_TAG    the tag the release is for
#
# and it is deliberately quiet about being unconfigured: a release step that
# cannot run must not fail the build that produced the artifacts.
upload() {
    local api=${FORGEJO_API:-} token=${FORGEJO_TOKEN:-} tag=${FORGEJO_TAG:-}
    local id body payload

    if [ -z "$api" ] || [ -z "$token" ] || [ -z "$tag" ]; then
        echo "  upload: not configured (FORGEJO_API/FORGEJO_TOKEN/FORGEJO_TAG)"
        return 0
    fi
    [ -d "$OUT" ] || { echo "  upload: nothing in $OUT"; return 1; }

    # the release for this tag, created if it is not there yet
    id=$(curl -sS -H "Authorization: token $token" \
             "$api/releases/tags/$tag" 2> /dev/null \
         | python3 -c 'import json,sys
try:
    print(json.load(sys.stdin).get("id", ""))
except Exception:
    print("")')
    if [ -z "$id" ]; then
        payload=$(python3 - "$tag" <<'PY'
import json
import sys

print(json.dumps({
    "tag_name": sys.argv[1],
    "name": sys.argv[1],
    "body": "virtio9x driver pack - what each archive holds is its "
            "MANIFEST.txt.",
    "draft": False,
    "prerelease": False,
}))
PY
)
        body=$(curl -sS -X POST -H "Authorization: token $token" \
                    -H "Content-Type: application/json" \
                    -d "$payload" "$api/releases" 2> /dev/null)
        id=$(printf '%s' "$body" | python3 -c 'import json,sys
try:
    print(json.load(sys.stdin).get("id", ""))
except Exception:
    print("")')
    fi
    if [ -z "$id" ]; then
        echo "  upload: could not create or find a release for $tag"
        return 1
    fi

    local f
    for f in "$OUT"/*.tar.zst "$OUT"/*.zip "$OUT"/*.img "$OUT"/*.iso \
             "$OUT"/SHA256SUMS; do
        [ -f "$f" ] || continue
        # An asset of the same name is replaced, so re-running a tag is safe.
        # The list endpoint is not trusted to filter by name: the assets are
        # listed and the name is matched here, because deleting the wrong asset
        # is not something to find out afterwards.
        local aid
        aid=$(curl -sS -H "Authorization: token $token" \
                  "$api/releases/$id/assets" \
              | python3 -c 'import json,sys
name = sys.argv[1]
try:
    assets = json.load(sys.stdin)
except Exception:
    assets = []
for a in (assets if isinstance(assets, list) else []):
    if a.get("name") == name:
        print(a.get("id", ""))
        break
else:
    print("")' "$(basename "$f")")
        if [ -n "$aid" ]; then
            curl -sS -X DELETE -H "Authorization: token $token" \
                "$api/releases/assets/$aid" > /dev/null
        fi
        if curl -sS -f -X POST -H "Authorization: token $token" \
                -H "Content-Type: application/octet-stream" \
                --data-binary "@$f" \
                "$api/releases/$id/assets?name=$(basename "$f")" > /dev/null; then
            echo "  upload: $(basename "$f")"
        else
            echo "  upload: $(basename "$f") FAILED"
        fi
    done
    return 0
}

# mkmedia <kind> <side> <stage> <out> <version> [<boot-floppy>]
#   The floppy and CD images come from tools/mkmedia.py, which is Python and
#   needs nothing but the standard library and mtools (both are already
#   required to build and test this tree).  A failure here is reported but not
#   fatal: the tar.zst and the zip are still a complete release, and a runner
#   without mtools (or without the FreeDOS boot image the DOS floppy needs)
#   must still be able to package them.
mkmedia() {
    local kind="$1" side="$2" stage="$3" out="$4" ver="$5" boot="${6:-}"
    local args=( "$ROOT/tools/mkmedia.py" "$kind" --side "$side"
                 --stage "$stage" --out "$out" --version "$ver" )
    [ -n "$boot" ] && args+=( --boot-floppy "$boot" )
    if python3 "${args[@]}"; then
        return 0
    fi
    echo "  ! $side $kind image not built (see above)"
    return 1
}

# -------------------------------------------------------------------- main ---
ver=$(version)

case "$what" in
dos | win9x)
    echo "=== virtio9x release bundle: $what $ver ==="
    make_archive "$what" "$ver" || exit 1
    ;;
all)
    echo "=== virtio9x release bundles ($ver) ==="
    rc=0
    make_archive dos "$ver" || rc=1
    make_archive win9x "$ver" || rc=1
    [ $rc = 0 ] || exit 1
    ;;
upload)
    upload || exit 1
    exit 0
    ;;
*)
    echo "usage: $0 [all|dos|win9x|upload]" >&2
    exit 2
    ;;
esac

# SHA256SUMS covers the archives themselves, which is what a download page and
# a `sha256sum -c` want
if have sha256sum; then
    ( cd "$OUT" && find . -maxdepth 1 -type f \
          \( -name '*.tar.zst' -o -name '*.zip' \
             -o -name '*.img' -o -name '*.iso' \) \
          | sed 's|^\./||' | sort | xargs sha256sum > SHA256SUMS )
    echo "  checksums: $OUT/SHA256SUMS"
    sed 's/^/    /' "$OUT/SHA256SUMS"
fi

# The media are part of the release, not a bonus: a machine that has neither
# tar nor zstd (which is every DOS and every 9x machine) cannot unpack the
# archive at all.  So a media build that failed is reported and fails the run -
# the archives are still there, but the thing is not a release.
if [ "$rc_media" != 0 ]; then
    echo "  ! the floppy/CD images could not be built: see the errors above"
    echo "    (they need python3 and mtools; the DOS ones also need the"
    echo "     FreeDOS boot image, FD_BOOT - see tools/ci_deps.sh)"
    exit 1
fi
echo "=== done ==="
