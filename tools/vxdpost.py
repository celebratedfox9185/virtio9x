#!/usr/bin/env python3
"""vxdpost.py - put a linked 9x VxD into the shape the 9x loader accepts.

    tools/vxdpost.py --verify build/vscon9x.vxd      # check only (CI uses this)
    tools/vxdpost.py --fix build/vscon9x.vxd         # patch in place

Two things a VxD file has to get right before Windows 9x will load it, and
`wlink format windows vxd` gets neither, so the build runs this after the link
(the same way tools/mpdpost.py fixes the miniport's import module name):

1. **Every object must be of a type the loader knows.**  VXDLDR's object type
   is derived from the LE object flags - executable, shared, discardable,
   preload, resident, 32-bit, IOPL - and *one* object outside the list makes the
   whole driver invalid, which on 9x shows up as "the VxD does not load and
   nothing complains about it" (the earlier rounds' symptom).  Measured against
   the 50 in-box VxDs in this machine's WINDOWS\\SYSTEM, only these eight
   combinations ever occur:

       0x2005  32-bit, swappable, loadoncall, code
       0x2015  32-bit, swappable, discardable, code
       0x2045  32-bit, swappable, preload, code
       0x2023  32-bit, swappable, shared data
       0x1005  16-bit, 16:16 alias, swappable, loadoncall, code
       0xa005 / 0xa045 / 0xa055   the same with IOPL

   wlink writes a LOCKDATA segment (the DDB's own segment, `_LDATA`) as
   0x2043 - 32-bit, swappable, preload, *writable data without the shared
   bit* - which is not one of them (the data types 9x knows are "shared data"
   with flag 0x20).  Adding the shared bit gives 0x2063, the preload form of
   the 0x2023 an in-box VxD uses.  (A 16-bit object - 0x1043 - is what a nasm
   file linked without `section _TEXT class=CODE use32` produces; this pass
   cannot repair that, it only refuses it.  See win9x/common/io32.asm.)

2. **The DDB has to carry the fields MS's own VxDs carry - as values, not as
   ASCII.**  The DDK's `Declare_Virtual_Device` expands to a DDB whose SDK
   version is DDK_VERSION (0x040A for the 98 DDK), whose
   DDB_Prev/DDB_Size/DDB_Reserved1..3 hold the initialisers 'Prev'(0x50726576)
   / 0x50 / 'Rsv1','Rsv2','Rsv3' packed the way MSVC packs a multi-character
   constant, and whose device version is DDK_VERSION >> 8 / DDK_VERSION & 0xFF.
   `DDB_Prev` is the one the loader *checks* (see DDB_PREV below): 9x's loader
   compares its value against 0x50726576 and refuses anything else with
   "built with an old beta version of Windows DDK", which is what every VxD
   this tree built used to be told.

The LE header's target Windows version (offset 0xC2) is set to 0x040A as well:
the in-box VxDs carry 0x0400 or 0x040A, never 0x030A.

Everything here is a *file* transform, deliberately: the authoritative fix for
the segment attributes is in the assembly sources (nasm's default OMF segment
is 16-bit) and in this pass for what the linker cannot express.
"""
import argparse
import os
import struct
import sys

# vxdpatch lives beside this file, so the path is set before the import;
# ruff's E402 does not fire on an import that follows a sys.path change.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vxdpatch import VxD

# The object flag combinations that occur in the in-box 98 VxDs, plus
# 0x2063 - the preload form of the in-box "shared data" 0x2023, which is the
# type of the object this build's DDB lives in (9x does not allow a loadoncall
# object to contain the DDB, so 0x2023 itself is not an option there).
LEGAL_FLAGS = {0x1005, 0x2005, 0x2015, 0x2023, 0x2063, 0xa005, 0xa045,
               0xa055, 0x2045}

# what wlink writes -> what 9x accepts (the missing "shared data" bit)
FIX_FLAGS = {0x2043: 0x2063}

DDB_SDK_98 = 0x040A
WIN_VERSION_98 = 0x040A

# The DDB initialisers MS's own linker writes, **as the dword values they are**.
#
# `DDB_Prev` is not a string in the file: MSVC packs a multi-character constant
# with the first character in the most significant byte, so `'Prev'` is the
# *value* 0x50726576 and the four bytes it occupies in the file are
# 76 65 72 50 ("verP" read forwards).  Writing the ASCII bytes "P","r","e","v"
# - what this pass used to do - stores 0x76657250, and 9x's loader compares the
# **value**.  This is the predicate behind "A device file which may be needed to
# run Windows is built with an old beta version of Windows DDK": in
# VMM32.VXD's loader (file offset 0x366C, the carry-returning check the message
# path at 0x364C follows) the test is literally
#
#     cmp dword [bx], 0x50726576      ; DDB_Prev == 'Prev'
#     jnz  refuse                     ; -> message, driver not loaded
#
# so a file with the bytes reversed looks like a Windows 3.0 beta DDK VxD and
# is refused on every boot.  Measured on the in-box 98 VxDs: every one of them
# carries 0x50726576 / 0x52737631..33 (FILESEC.VXD, VFD.VXD, ...), none carries
# the ASCII byte order.  See docs/win9x-vxd-load.md.
DDB_PREV = 0x50726576               # 'Prev' packed by MSVC
DDB_SIZE = 0x50                     # sizeof(VxD_Desc_Block)
DDB_RSV = (0x52737631, 0x52737632, 0x52737633)   # 'Rsv1','Rsv2','Rsv3'


def analyse(v, verbose=True):
    """Everything this pass checks, as a list of (what, ok, detail)."""
    out = []
    objs = v.objects()
    for o in objs:
        ok = o["flags"] in LEGAL_FLAGS
        out.append(("object %d flags %#06x" % (o["idx"], o["flags"]), ok,
                    "legal" if ok else
                    ("-> %#06x" % FIX_FLAGS[o["flags"]]
                     if o["flags"] in FIX_FLAGS else
                     "** not a type 9x loads **")))
    dd = v.ddb()
    if dd is None:
        out.append(("DDB", False, "** the entry table does not point at one **"))
        return out
    out.append(("DDB_SDK_Version", dd["sdk"] == DDB_SDK_98,
                "%#06x" % dd["sdk"]))
    out.append(("DDB_Dev version", (dd["major"], dd["minor"]) == (4, 10),
                "%d.%d" % (dd["major"], dd["minor"])))
    rsv_ok = (dd.get("rsv1"), dd.get("rsv2"), dd.get("rsv3")) == DDB_RSV
    out.append(("DDB_Prev/DDB_Size/DDB_Reserved", dd["size"] == DDB_SIZE and
                dd["prev"] == DDB_PREV and rsv_ok,
                "prev %#x%s size %#x" %
                (dd["prev"], "" if dd["prev"] == DDB_PREV else
                 " (want %#x)" % DDB_PREV, dd["size"])))
    out.append(("LE target Windows version",
                v.header_fields()["win_version"] == WIN_VERSION_98,
                "%#06x" % v.header_fields()["win_version"]))
    # the control procedure is a VxD *procedure* in the code object: the field
    # has to be relocated at load time unless it already lives in the DDB's own
    # object (a C function with a stack frame is the wrong shape - see
    # win9x/common/vxdctl.asm)
    page = objs[dd["object"] - 1]
    page_no = page["first_page"] + dd["offset"] // v.pagesize
    page_off = dd["offset"] % v.pagesize
    fx = v.relocated(page_no, page_off + 24)
    same_obj = dd["control"] and fx and fx[1] == dd["object"]
    out.append(("DDB_Control_Proc relocation", bool(fx) or same_obj,
                "object %d + %#x" % (fx[1], fx[2]) if fx else "** none **"))
    return out


def fix(v, flags_only=False, metadata_only=False, set_flags=None):
    changed = []
    d = v.data
    if metadata_only:
        objs = []
    else:
        objs = v.objects()
    if set_flags is not None:
        # the experiment knob: 0x2045 is what the object holding the DDB is in
        # 48 of the 49 in-box VxDs (preload code), and wlink marks the merged
        # segment that holds it as data (0x2043/0x2063)
        for o in objs:
            struct.pack_into("<I", d, v.objtab + (o["idx"] - 1) * 24 + 8,
                             set_flags)
            changed.append("object %d flags %#06x -> %#06x (forced)"
                           % (o["idx"], o["flags"], set_flags))
        if flags_only:
            return changed
    for o in objs:
        if set_flags is not None:
            continue
        if o["flags"] in LEGAL_FLAGS:
            continue
        if o["flags"] not in FIX_FLAGS:
            raise SystemExit(
                "object %d has flags %#06x, which is not a type 9x loads and "
                "not one this pass knows how to repair - the assembly sources "
                "probably lost their `section ... use32` (see "
                "win9x/common/io32.asm)"
                % (o["idx"], o["flags"]))
        new = FIX_FLAGS[o["flags"]]
        struct.pack_into("<I", d, v.objtab + (o["idx"] - 1) * 24 + 8, new)
        changed.append("object %d flags %#06x -> %#06x (shared data)"
                       % (o["idx"], o["flags"], new))
    if flags_only:
        return changed
    dd = v.ddb()
    if dd is None:
        raise SystemExit("no DDB in %s" % v.path)
    off = dd["file"]
    struct.pack_into("<H", d, off + 4, DDB_SDK_98)
    d[off + 8], d[off + 9] = 4, 10
    # the four initialiser dwords, as values (see DDB_PREV above: this is the
    # field 9x's loader checks, and getting its byte order wrong is what made
    # every VxD in this tree refuse to load)
    struct.pack_into("<I", d, off + 60, DDB_PREV)
    struct.pack_into("<I", d, off + 64, DDB_SIZE)
    for i, val in enumerate(DDB_RSV):
        struct.pack_into("<I", d, off + 68 + 4 * i, val)
    if v.header_fields()["win_version"] != WIN_VERSION_98:
        struct.pack_into("<H", d, v.le + 0xC2, WIN_VERSION_98)
        changed.append("LE target Windows version -> %#06x" % WIN_VERSION_98)
    changed.append("DDB: SDK %#06x, dev 4.10, Prev/Size/Rsv initialisers"
                   % DDB_SDK_98)
    return changed


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("vxd")
    ap.add_argument("--verify", action="store_true",
                    help="only report (exit 1 if anything needs a fix)")
    ap.add_argument("--fix", action="store_true", help="patch the file")
    ap.add_argument("--flags-only", action="store_true",
                    help="fix only the LE object attributes (the load "
                         "experiment separates the two halves)")
    ap.add_argument("--metadata-only", action="store_true",
                    help="fix only the DDB/LE header values")
    ap.add_argument("--set-flags", type=lambda s: int(s, 0), metavar="FLAGS",
                    help="force every LE object's flags (experiments only)")
    args = ap.parse_args()

    v = VxD(args.vxd)
    rows = analyse(v)
    bad = 0
    for what, ok, detail in rows:
        print("  %-42s %-8s %s" % (what, "ok" if ok else "NEEDS FIX", detail))
        bad += 0 if ok else 1
    if args.fix:
        for line in fix(v, flags_only=args.flags_only,
                        metadata_only=args.metadata_only,
                        set_flags=args.set_flags):
            print("[vxdpost] %s" % line)
        v.save(args.vxd)
        print("[vxdpost] %s after the fix:" % args.vxd)
        for what, ok, detail in analyse(v):
            print("  %-42s %-8s %s" % (what, "ok" if ok else "STILL BAD",
                                       detail))
            bad += 0 if ok else 1
        bad = 0
    return 1 if (bad and args.verify) else 0


if __name__ == "__main__":
    sys.exit(main())
