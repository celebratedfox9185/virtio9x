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
        u32 = lambda o: struct.unpack("<I", d[o:o + 4])[0]
        u16 = lambda o: struct.unpack("<H", d[o:o + 2])[0]
        level, cpu, ostype, ver = u32(0x04), u16(0x08), u16(0x0A), u32(0x0C)
        flags, npages = u32(0x10), u32(0x14)
        eip_obj, eip, esp_obj, esp = u32(0x18), u32(0x1C), u32(0x20), u32(0x24)
        pagesize = u32(0x28)
        objtab, nobj = u32(0x40), u32(0x44)
        resname, entry = u32(0x58), u32(0x5C)
        impmodtab, nimpmod = u32(0x70), u32(0x74)
        nonres, nonressz = u32(0x7C), u32(0x80)
        print("== %s (%d bytes)" % (path, len(d)))
        print("   module level %#x  cpu %#x  os %d  flags %#x  pages %d x %d"
              % (level, cpu, ostype, flags, npages, pagesize))
        print("   entry point %#x:%#x  objects %d  imports %d"
              % (eip, esp, nobj, nimpmod))
        objs = []
        for i in range(nobj):
            b = d[objtab + i * 24:objtab + i * 24 + 24]
            size, base, oflags, pagemap, npages_o, res = struct.unpack(
                "<IIIIII", b)
            objs.append((base, size, oflags))
            print("   object %d base %#x size %#x flags %#x" %
                  (i + 1, base, size, oflags))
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
    sys.exit(main())
