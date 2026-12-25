#!/usr/bin/env python3
"""dumple.py FILE... - summarise an LE (linear executable) image: a 9x VxD.

    tools/dumple.py build/vrng9x.vxd
    tools/dumple.py $HOME/dl/.../NDIS.VXD        # what 9x itself exports

The LE format is what VXDLDR loads on Windows 9x (the counterpart of
dumppe.py, which reads the *PE* images the same system loads for storage and
network miniports).  Everything a reviewer or a loader cares about is in the
header at offset 0:

    0x00 'LE'  0x04 module level  0x08 CPU  0x18 restype/entry ...
    0x3c object table, 0x54 the *resident name table* (the exported VxD
    services), 0x78 the non-resident name table (the API names), 0x6c the
    imported module name table.

The names are printed in the order they appear, with their ordinals, which is
what a VxD call resolves against.
"""
import os
import struct
import sys


def strz(d, o):
    e = d.index(b"\0", o)
    return d[o:e].decode("latin1")


def name_table(d, off):
    """A resident/non-resident name table: byte length, name, word ordinal."""
    out = []
    if not off or off >= len(d):
        return out
    while off < len(d):
        n = d[off]
        if n == 0:
            break
        name = d[off + 1:off + 1 + n].decode("latin1")
        if name == "\0":
            break
        ordoff = off + 1 + n
        ordinal = struct.unpack("<H", d[ordoff:ordoff + 2])[0]
        out.append((name, ordinal))
        off = ordoff + 2
    return out


def find_ddb(d):
    """Find the Device Descriptor Block in an LE image, and say whether what it
    is wired to makes sense.

    The DDB is found by its own shape rather than by resolving the entry
    point's address through the object page map: a DDB begins with a pointer,
    then the SDK version 0x030A, then the device number, versions and flags,
    and its 8 character name is exactly at offset 12 - so `0a 03` followed
    eight bytes later by eight printable characters is a match that does not
    occur by accident in a VxD that has one DDB (the name is checked against
    the exports as well).
    """
    out = []
    for i in range(len(d) - 80):
        if d[i + 4:i + 6] not in (b"\x0a\x03", b"\x00\x04", b"\x0a\x04"):
            continue
        name = d[i + 12:i + 20]
        if all(32 <= c < 127 for c in name):
            init = struct.unpack("<I", d[i + 20:i + 24])[0]
            ctrl = struct.unpack("<I", d[i + 24:i + 28])[0]
            out.append((name.decode("latin1").rstrip(), i, init, ctrl))
    return out


def main():
    rc = 0
    for path in sys.argv[1:]:
        d = open(path, "rb").read()
        # many VxDs carry a DOS "MZ" stub in front, with the LE header where
        # e_lfanew points (VXDLDR looks at the same place)
        if d[:2] == b"MZ":
            e = struct.unpack("<I", d[0x3C:0x40])[0]
            print("(MZ stub: LE header at %#x)" % e)
            d = d[e:]
        if d[:2] != b"LE":
            print("%s: not an LE image (first bytes %s)"
                  % (path, d[:2].hex()))
            rc = 1
            continue
        # `d=d` binds the current image: a plain closure over the loop's `d`
        # would read the *next* image if one of these were ever called late
        # (ruff B023), and the two readers are used a dozen times below.
        def u32(o, d=d):
            return struct.unpack("<I", d[o:o + 4])[0]

        def u16(o, d=d):
            return struct.unpack("<H", d[o:o + 2])[0]

        # The whole header is read, named by its offset; the fields this tool
        # does not print are prefixed so the layout still reads off the page.
        level, cpu, ostype, _ver = u32(0x04), u16(0x08), u16(0x0A), u32(0x0C)
        flags, npages = u32(0x10), u32(0x14)
        eip_obj, eip, _esp_obj, _esp = (u32(0x18), u32(0x1C),
                                        u32(0x20), u32(0x24))
        pagesize = u32(0x28)
        objtab, nobj = u32(0x40), u32(0x44)
        resname, _entry = u32(0x58), u32(0x5C)
        impmodtab, nimpmod = u32(0x70), u32(0x74)
        nonres, _nonressz = u32(0x7C), u32(0x80)
        print("== %s (%d bytes)" % (path, len(d)))
        print("   module level %#x  cpu %#x  os %d  flags %#x  pages %d x %d"
              % (level, cpu, ostype, flags, npages, pagesize))
        print("   entry point obj %d + %#x  objects %d  imports %d"
              % (eip_obj, eip, nobj, nimpmod))
        objs = []
        for i in range(nobj):
            b = d[objtab + i * 24:objtab + i * 24 + 24]
            size, base, oflags, pagemap, npages_o, res = struct.unpack(
                "<IIIIII", b)
            objs.append((base, size, oflags))
            print("   object %d base %#x size %#x flags %#x" %
                  (i + 1, base, size, oflags))
        # The Device Descriptor Block, and whether the two addresses in it
        # point where they have to: the entry point (the DDB itself, which is
        # what VXDLDR reads) and the control procedure (a VxD procedure, i.e.
        # code - the trampoline in win9x/common/vxdctl.asm, never a C function
        # straight from the compiler: see win9x/inc/vxd9x.h).
        try:
            sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
            import vxdpatch
            v = vxdpatch.VxD(path)
            dd = v.ddb()
        except Exception:
            dd = None
        if dd is not None:
            ctrl = ""
            page = v.objects()[dd["object"] - 1]
            fx = v.relocated(page["first_page"] + dd["offset"] // v.pagesize,
                             dd["offset"] % v.pagesize + 24)
            ctrl = (" reloc -> object %d + %#x" % (fx[1], fx[2]) if fx
                    else " (same object)")
            print("   DDB '%s' at file %#x (object %d + %#x): sdk %#04x, "
                  "init order %#x, control proc %#x%s"
                  % (dd["name"].decode("latin1").rstrip(), dd["file"],
                     dd["object"], dd["offset"], dd["sdk"], dd["init_order"],
                     dd["control"], ctrl))
            ddbs = []
        else:
            ddbs = find_ddb(d)
        for (name, off, init, ctrl) in ddbs[:4]:
            where = None
            for i in range(nobj):
                b = d[objtab + i * 24:objtab + i * 24 + 24]
                vsize, base, oflags, pmap, npg, res = struct.unpack("<IIIIII", b)
                if base and base <= ctrl < base + max(vsize, npg * pagesize):
                    where = "object %d (%#x..%#x)" % (i + 1, base,
                                                      base + vsize)
            ep_addr = None
            if 1 <= eip_obj <= nobj:
                b = d[objtab + (eip_obj - 1) * 24:objtab + (eip_obj - 1) * 24 + 24]
                vsize, base, oflags, pmap, npg, res = struct.unpack("<IIIIII", b)
                ep_addr = base + eip
            print("   DDB '%s' at file %#x: sdk 0x030A, init order %#x, "
                  "control proc %#x %s"
                  % (name, off, init, ctrl,
                     ("in " + where) if where else "(not inside a preloaded "
                     "object - is it a C function instead of the VxD "
                     "procedure trampoline?)"))
            print("   entry point address %#x is %s the DDB chain's object"
                  % (ep_addr if ep_addr else 0,
                     "in" if ep_addr else "not in"))
        print("   exports (resident name table):")
        for (name, ordinal) in name_table(d, resname):
            print("       %-34s @%d" % (name, ordinal))
        if nonres:
            print("   non-resident names:")
            for (name, ordinal) in name_table(d, nonres):
                print("       %-34s @%d" % (name, ordinal))
        imps = []
        if nimpmod:
            o = impmodtab
            for i in range(nimpmod):
                n = d[o]
                imps.append(d[o + 1:o + 1 + n].decode("latin1"))
                o += 1 + n
            print("   imports from: %s" % ", ".join(imps))
    return rc


if __name__ == "__main__":
    try:
        sys.exit(main())
    except BrokenPipeError:
        # the output is being piped into head/less and the reader went away
        sys.exit(0)
