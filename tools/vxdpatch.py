#!/usr/bin/env python3
"""vxdpatch.py - read (and, for experiments, rewrite) the LE header and the
Device Descriptor Block of a Windows 9x VxD.

    tools/vxdpatch.py --list build/vscon9x.vxd
    tools/vxdpatch.py --list ~/.../VFD.VXD              # an in-box one
    tools/vxdpatch.py --ms-like IN.VXD OUT.VXD          # header + DDB as MS's
                                                        # own VxDs have them

Why this exists
---------------
Windows 9x loads a VxD as a linear executable: the file is an MZ stub whose
e_lfanew points at an LE header, and the loader finds the driver through
**the LE Entry Table** (field 0x5C), not through the LE header's own entry
point: a text entry there names the object and the offset of the Device
Descriptor Block inside it.  Real VxDs leave the LE entry point (0x18/0x1C)
zero and use the entry table; `wlink format windows vxd` writes both.

Getting from "object n + offset x" to a byte in the file needs the object page
map: every object owns a run of logical pages (object table field 0x0C/0x10),
each logical page names a 1-based *physical* page (3 bytes + a type byte), and
the physical pages are stored consecutively from the offset in LE header field
0x80.  Reading the DDB therefore means doing the page map arithmetic, which is
what this tool does - the heuristic scan dumple.py used to do found the DDB
only by accident (and found the wrong one when a file carries more than one
DDB-shaped block, e.g. the DDB skeleton the DDK's linker keeps in the header
region).

The DDB fields the loader cares about, and what MS's own 98 VxDs carry
(measured, see docs/win9x-vxd-load.md):

    DDB_SDK_Version        0x040A for the 98 DDK, 0x030A for the 3.10 SDK
    DDB_Req_Device_Number  UNDEFINED_DEVICE_ID (0) unless the VxD has services
    DDB_Prev/Size/Reserved 0x50726576 / 0x50 / 0x52737631..33 - the DDK
                           macro's own initialisers 'Prev' / 0x50 /
                           'Rsv1','Rsv2','Rsv3' **as MSVC packs a
                           multi-character constant** (first char in the high
                           byte).  DDB_Prev is the field 9x's loader compares
                           against 0x50726576; writing its ASCII bytes in file
                           order stores 0x76657250 and gets the driver refused
                           as "built with an old beta version of Windows DDK".
    LE header 0xC0/0xC2    the VxD ID and the target Windows version (040Ah)
"""
import argparse
import struct
import sys

DDB_END = 0x50                     # sizeof(VxD_Desc_Block) - DDB_Size's value
# the initialisers as the *values* MSVC writes ('Prev' packs to 0x50726576,
# i.e. the bytes 76 65 72 50 in the file - see the docstring)
DDB_PREV = 0x50726576
DDB_INIT = {
    60: DDB_PREV,
    64: 0x50,
    68: 0x52737631,
    72: 0x52737632,
    76: 0x52737633,
}


def u16(d, o):
    return struct.unpack_from("<H", d, o)[0]


def u32(d, o):
    return struct.unpack_from("<I", d, o)[0]


class VxD(object):
    def __init__(self, path):
        self.path = path
        self.data = bytearray(open(path, "rb").read())
        d = self.data
        if d[:2] != b"MZ":
            raise SystemExit("%s: not an MZ executable (a VxD must be one)"
                             % path)
        self.le = u32(d, 0x3C)                 # e_lfanew -> LE header
        if d[self.le:self.le + 2] != b"LE":
            raise SystemExit("%s: MZ stub does not point at an LE header"
                             % path)
        h = self.le
        self.nobj = u32(d, h + 0x44)
        self.objtab = h + u32(d, h + 0x40)
        self.pagemap = h + u32(d, h + 0x48)
        self.pagesize = u32(d, h + 0x28) or 4096
        # field 0x80: offset from the *start of the file* to the first
        # physical page (the VxD reading of the field; see the module doc)
        self.first_page = u32(d, h + 0x80)

    # ---- the object table and the page map -------------------------
    def objects(self):
        out = []
        for i in range(self.nobj):
            o = self.objtab + i * 24
            size, base, flags, pmap, npages = struct.unpack_from("<IIIII",
                                                                self.data, o)
            out.append(dict(idx=i + 1, size=size, base=base, flags=flags,
                            first_page=pmap, npages=npages))
        return out

    def page_file_offset(self, phys):
        """File offset of physical page `phys` (1-based)."""
        return self.first_page + (phys - 1) * self.pagesize

    def phys_of_logical(self, page):
        """page is 1-based; returns (physical page, type byte)."""
        o = self.pagemap + (page - 1) * 4
        b = self.data[o:o + 4]
        phys = (b[0] << 16) | (b[1] << 8) | b[2]
        return phys, b[3]

    def offset_in_file(self, objno, off):
        """File offset of `off` bytes into object `objno` (1-based)."""
        o = self.objects()[objno - 1]
        page = o["first_page"] + off // self.pagesize
        phys, ptype = self.phys_of_logical(page)
        if not phys:
            return None
        return self.page_file_offset(phys) + off % self.pagesize

    # ---- the entry table (where the loader finds the DDB) ----------
    def entry_table(self):
        """(count, bundle type, object, ddb offset, raw bytes)."""
        et = self.le + u32(self.data, self.le + 0x5C)
        n, btype, obj = self.data[et], self.data[et + 1], u16(self.data,
                                                              et + 2)
        # a type 3 bundle: a flags byte and the dword offset follow
        ddb = u32(self.data, et + 5)
        raw = bytes(self.data[et:et + 10])
        return n, btype, obj, ddb, raw

    def ddb_offset(self):
        n, btype, obj, ddb, raw = self.entry_table()
        if n and (btype & 0x7F) == 3 and 1 <= obj <= self.nobj:
            return self.offset_in_file(obj, ddb), obj, ddb
        return None, obj, ddb

    # ---- the DDB ---------------------------------------------------
    def ddb(self):
        off, obj, rel = self.ddb_offset()
        if off is None:
            return None
        d = self.data
        return dict(file=off, object=obj, offset=rel,
                    sdk=u16(d, off + 4),
                    req_device=u16(d, off + 6),
                    major=d[off + 8], minor=d[off + 9],
                    flags=u16(d, off + 10),
                    name=bytes(d[off + 12:off + 20]),
                    init_order=u32(d, off + 20),
                    control=u32(d, off + 24),
                    prev=u32(d, off + 60), size=u32(d, off + 64),
                    rsv1=u32(d, off + 68), rsv2=u32(d, off + 72),
                    rsv3=u32(d, off + 76))

    def header_fields(self):
        h = self.le
        d = self.data
        return dict(module_flags=u32(d, h + 0x10), num_pages=u32(d, h + 0x14),
                    eip_object=u32(d, h + 0x18), eip=u32(d, h + 0x1C),
                    vxd_id=u16(d, h + 0xC0), win_version=u16(d, h + 0xC2))

    # ---- fixups ----------------------------------------------------
    def fixups(self):
        """Every relocation in the image: (page, source offset in page, kind,
        target object, target offset).

        A VxD is loaded at an address it does not know when it is linked, so
        any absolute address stored in its data (the DDB's control procedure,
        for one) has to carry a fixup.  The Fixup Page Table holds one dword
        per page - the offset of that page's first record in the Fixup Record
        Table - which is what makes it possible to ask "is *this* field
        relocated?" instead of hoping.
        """
        d = self.data
        h = self.le
        fpt = h + u32(d, h + 0x68)
        frt = h + u32(d, h + 0x6C)
        npages = u32(d, h + 0x14)
        out = []
        for page in range(1, npages + 1):
            a = u32(d, fpt + (page - 1) * 4)
            b = u32(d, fpt + page * 4) if page < npages else None
            o = frt + a
            while True:
                if b is not None and o - frt >= b:
                    break
                if o + 2 > len(d):
                    break
                flags = u16(d, o)
                o += 2
                kind = flags & 0x0F
                multi = bool(flags & 0x20)
                external = (flags & 0x0300) == 0x0100
                wide_src = bool(flags & 0x1000)
                wide_obj = bool(flags & 0x4000)
                if external:
                    # external fixups are not usable in a VxD file; skip the
                    # record rather than misparse it
                    break
                if multi:
                    n = d[o]
                    o += 1
                    srcs = list(d[o:o + n])
                    o += n
                else:
                    srcs = [u16(d, o)]
                    o += 2
                obj = u16(d, o) if wide_obj else d[o]
                o += 2 if wide_obj else 1
                tgt = u32(d, o) if wide_src else u16(d, o)
                o += 4 if wide_src else 2
                for s in srcs:
                    out.append((page, s, kind, obj, tgt))
                if a == b:
                    break
            if b is None:
                break
        return out

    def relocated(self, page, off_in_page):
        """The fixup, if any, that covers this byte in this page."""
        for (p, s, kind, obj, tgt) in self.fixups():
            if p == page and s == off_in_page:
                return (kind, obj, tgt)
        return None

    def resident_names(self):
        h = self.le + u32(self.data, self.le + 0x58)
        d = self.data
        out = []
        while d[h]:
            n = d[h]
            out.append(bytes(d[h + 1:h + 1 + n]))
            h += 1 + n + 2
        return out

    # ---- reporting -------------------------------------------------
    def report(self):
        hf = self.header_fields()
        print("== %s (%d bytes, LE at %#x)" % (self.path, len(self.data),
                                               self.le))
        print("   module flags %#x   pages %d x %#x   first physical page %#x"
              % (hf["module_flags"], hf["num_pages"], self.pagesize,
                 self.first_page))
        print("   LE entry point: object %d + %#x%s"
              % (hf["eip_object"], hf["eip"],
                 "  (0 = unset, as in MS's own VxDs)"
                 if hf["eip_object"] == 0 else ""))
        print("   VxD ID %#x   target Windows version %#04x"
              % (hf["vxd_id"], hf["win_version"]))
        print("   objects:")
        for o in self.objects():
            print("      %d: size %#06x flags %#06x pages %d..%d"
                  % (o["idx"], o["size"], o["flags"], o["first_page"],
                     o["first_page"] + o["npages"] - 1))
        n, btype, obj, ddb, raw = self.entry_table()
        print("   entry table at %#x: %s -> object %d + %#x"
              % (self.le + u32(self.data, self.le + 0x5C), raw.hex(), obj, ddb))
        dd = self.ddb()
        if dd is None:
            print("   ! no usable entry table entry: this file is not a VxD "
                  "the 9x loader can find a DDB in")
            return 1
        print("   DDB at file %#x (object %d + %#x):"
              % (dd["file"], dd["object"], dd["offset"]))
        print("      SDK version %#06x   req device %#06x   dev %d.%d   "
              "flags %#06x   init order %#010x" %
              (dd["sdk"], dd["req_device"], dd["major"], dd["minor"],
               dd["flags"], dd["init_order"]))
        print("      name %r   control proc %#010x" % (dd["name"],
                                                       dd["control"]))
        print("      prev %s   size %#x   rsv %s"
              % (self._lit(dd["prev"], "Prev"), dd["size"],
                 " ".join(self._lit(x, n2) for x, n2 in
                          ((dd["rsv1"], "Rsv1"), (dd["rsv2"], "Rsv2"),
                           (dd["rsv3"], "Rsv3")))))
        for what, val in (("SDK version", dd["sdk"] == 0x40A),
                          ("DDB size 0x50", dd["size"] == DDB_END),
                          (("'Prev' initialiser (0x50726576, what the "
                            "loader checks)"), dd["prev"] == DDB_PREV),
                          ("win version 0x40A",
                           self.header_fields()["win_version"] == 0x40A)):
            if not val:
                print("      - differs from MS's own 98 VxDs: %s" % what)
        # the control procedure is an address in *another* object (the
        # trampoline in vxdctl.asm), so the DDB field has to be relocated at
        # load time - a VxD whose DDB_Control_Proc carries no fixup jumps to an
        # object-relative offset and dies
        page = self.objects()[dd["object"] - 1]
        page_no = page["first_page"] + dd["offset"] // self.pagesize
        page_off = dd["offset"] % self.pagesize
        fx = self.relocated(page_no, page_off + 24)
        rel = self.relocated(page_no, page_off + 0)
        print("      load-time relocations: DDB_Control_Proc %s, DDB_Next %s"
              % ("-> object %d + %#x" % (fx[1], fx[2]) if fx else
                 "** NOT RELOCATED **",
                 "-> object %d + %#x" % (rel[1], rel[2]) if rel else "-"))
        if not fx:
            print("      ! without that fixup the field holds an offset inside "
                  "its object, not an address")
        print("   resident names: %s"
              % ", ".join(repr(x) for x in self.resident_names()))
        return 0

    @staticmethod
    def _lit(v, expect):
        # `expect` is the initialiser's value ('Prev' -> 0x50726576), not its
        # ASCII bytes: the file holds the dword little-endian, which reads
        # "verP" forwards for 'Prev' (see the module docstring)
        if v == int.from_bytes(expect.encode(), "big"):
            return "%r" % expect
        return "%#x" % v

    # ---- patching (used by the load experiments) -------------------
    def patch(self, name=None, sdk=None, win_version=None, module_flags=None,
              dev=None, ms_like=False, zero_eip=False, entry_flags=None,
              vxd_id=None, control_proc=None, init_order=None):
        off, obj, rel = self.ddb_offset()
        if off is None:
            raise SystemExit("no DDB to patch")
        d = self.data
        if ms_like:
            sdk = 0x40A if sdk is None else sdk
            win_version = 0x40A if win_version is None else win_version
            dev = (4, 10) if dev is None else dev
            for o, v in DDB_INIT.items():
                if isinstance(v, bytes):
                    d[off + o:off + o + 4] = v
                else:
                    struct.pack_into("<I", d, off + o, v)
        if name is not None:
            nm = name.upper().ljust(8)[:8].encode()
            old = bytes(d[off + 12:off + 20])
            d[off + 12:off + 20] = nm
            # the resident names table entry has to agree, or VMM ends up with
            # two names for one driver
            rn = self.le + u32(d, self.le + 0x58)
            for _ in range(8):
                if not d[rn]:
                    break
                n = d[rn]
                res = bytes(d[rn + 1:rn + 1 + n])
                if res in (old, old.rstrip(b" ")):
                    # the resident name is what the loader reads the driver's
                    # name from, and in MS's files it is the DDB name - a
                    # mismatch between the two is not something to leave in a
                    # file that is being tested
                    new = nm if len(nm) == n else nm.rstrip(b" ")
                    if len(new) != n:
                        # the entry is a length byte + name + ordinal; a
                        # different length would move everything after it, so
                        # only same-length renames happen here
                        print("  ! resident name %r not renamed (length %d -> "
                              "%d would move the table)" % (res, n, len(new)))
                    else:
                        d[rn + 1:rn + 1 + n] = new
                rn += 1 + n + 2
        if sdk is not None:
            struct.pack_into("<H", d, off + 4, sdk)
        if dev is not None:
            d[off + 8], d[off + 9] = dev
        if win_version is not None:
            struct.pack_into("<H", d, self.le + 0xC2, win_version)
        if module_flags is not None:
            struct.pack_into("<I", d, self.le + 0x10, module_flags)
        if control_proc is not None:
            struct.pack_into("<I", d, off + 24, control_proc)
        if init_order is not None:
            struct.pack_into("<I", d, off + 20, init_order)
        if vxd_id is not None:
            # the VxD ID lives in the LE header (0xC0) and is duplicated in
            # the DDB's DDB_Req_Device_Number; VMM uses it to tell one driver
            # from another (two VxDs with the same ID: "Duplicated device")
            struct.pack_into("<H", d, self.le + 0xC0, vxd_id)
            struct.pack_into("<H", d, off + 6, vxd_id)
        if entry_flags is not None:
            # the byte after the bundle's object number.  MS's linker writes
            # 03h there, wlink 01h; it is what says how the entry point offset
            # that follows is to be read, and a loader that expects MS's value
            # reads the DDB out of the wrong place ("built with an old beta
            # version of Windows DDK").
            et = self.le + struct.unpack_from("<I", d, self.le + 0x5C)[0]
            d[et + 4] = entry_flags
        if zero_eip:
            # MS's own VxDs leave the LE header's own entry point unset (0/0)
            # and let the *entry table* point at the DDB; wlink writes both,
            # and 9x's real-mode loader reads a DDB out of the wrong place
            # when the entry point is set ("built with an old beta version of
            # Windows DDK")
            struct.pack_into("<I", d, self.le + 0x18, 0)
            struct.pack_into("<I", d, self.le + 0x1C, 0)
        return self

    def align_pages(self, to=0x1000):
        """Pad the header region so the first physical page starts on a `to`
        boundary - MS's own VxDs all do (0x200/0x400/0x800/0x1000...), wlink
        writes whatever the header happened to end at (0x460, 0x4b8, ...).

        Every reference inside the file is object-relative, so shifting the
        page area only means moving the bytes and fixing the one dword at 0x80.
        """
        fp = self.first_page
        pad = (-fp) % to
        if not pad:
            return 0
        d = self.data
        self.data = bytearray(bytes(d[:fp]) + b"\0" * pad + bytes(d[fp:]))
        struct.pack_into("<I", self.data, self.le + 0x80, fp + pad)
        return pad

    def save(self, path):
        open(path, "wb").write(self.data)
        print("[vxdpatch] wrote %s" % path)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("src", help="the VxD to read")
    ap.add_argument("out", nargs="?", help="the VxD to write (with a patch)")
    ap.add_argument("--list", action="store_true", help="just report")
    ap.add_argument("--name", help="set DDB_Name (and the resident name)")
    ap.add_argument("--sdk", type=lambda s: int(s, 0), help="DDB_SDK_Version")
    ap.add_argument("--win-version", type=lambda s: int(s, 0),
                    help="the LE header's target Windows version (0xC2)")
    ap.add_argument("--module-flags", type=lambda s: int(s, 0),
                    help="the LE module flags (0x10)")
    ap.add_argument("--dev", help="DDB_Dev_Major.Minor, e.g. 4.10")
    ap.add_argument("--ms-like", action="store_true",
                    help="the SDK version, dev versions and Prev/Size/Rsv "
                         "initialisers MS's own 98 VxDs carry")
    ap.add_argument("--zero-eip", action="store_true",
                    help="clear the LE header's own entry point (MS's VxDs "
                         "leave it 0 and use the entry table)")
    ap.add_argument("--entry-flags", type=lambda s: int(s, 0),
                    help="the entry table bundle's flags byte (MS writes 03)")
    ap.add_argument("--vxd-id", type=lambda s: int(s, 0),
                    help="the VxD ID (LE header 0xC0 and DDB_Req_Device_Number)")
    ap.add_argument("--control-proc", type=lambda s: int(s, 0),
                    help="DDB_Control_Proc (experiments: 0 = none)")
    ap.add_argument("--init-order", type=lambda s: int(s, 0),
                    help="DDB_Init_Order")
    ap.add_argument("--align-pages", type=lambda s: int(s, 0), nargs="?",
                    const=0x1000, metavar="N",
                    help="pad to put the first physical page on an N boundary "
                         "(default 0x1000), as MS's VxDs have it")
    args = ap.parse_args()

    v = VxD(args.src)
    rc = v.report()
    if args.list:
        return rc
    if args.out is None:
        print("(nothing written: pass an output file to patch)")
        return rc
    dev = None
    if args.dev:
        a, _, b = args.dev.partition(".")
        dev = (int(a), int(b or 0))
    v.patch(name=args.name, sdk=args.sdk, win_version=args.win_version,
            module_flags=args.module_flags, dev=dev, ms_like=args.ms_like,
            zero_eip=args.zero_eip, entry_flags=args.entry_flags,
            vxd_id=args.vxd_id, control_proc=args.control_proc,
            init_order=args.init_order)
    if args.align_pages:
        print("[vxdpatch] padded %#x bytes before the first physical page"
              % v.align_pages(args.align_pages))
    v.save(args.out)
    print("[vxdpatch] %s after the patch:" % args.out)
    VxD(args.out).report()
    return 0


if __name__ == "__main__":
    sys.exit(main())
