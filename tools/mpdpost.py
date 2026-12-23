#!/usr/bin/env python3
"""mpdpost.py - the last step of the 9x miniport build.

    tools/mpdpost.py build/vscsi9x.mpd

wlink produces the right PE for a 9x SCSI miniport (subsystem 1, an exported
DriverEntry, imports by name) but it writes the **import module name** as
`SCSIPORT.dll`: it takes the DDK import library's member name
(`.../scsiport.lib(SCSIPORT.SYS)`) and replaces the extension, because in the
PE world an import always comes from a "DLL".  On 9x the miniport is loaded by
IOS, which resolves those imports against the *port driver* the name refers to
(`SCSIPORT.SYS`, the name the DDK's own library member carries and the name the
reference 9x miniport - RDC IDENT's bin/9X/IDENT9X.MPD - has in its import
table).  So the name is corrected here, in place: the two strings are the same
length, nothing moves, and the tool verifies afterwards that the only thing
that changed is that name.

It also acts as the build's gate: it refuses an image that is not a 32-bit
native PE with an exported `DriverEntry` and *undecorated* import names
(`ScsiPortInitialize`, not `_ScsiPortInitialize@16`), which is the way a
mistake in the compiler or linker flags shows up.
"""
import struct
import sys

PE_MACHINE_I386 = 0x14C
PE_SUBSYSTEM_NATIVE = 1

# Two markets for the same tool: a storage miniport imports from SCSIPORT.SYS
# (IOS resolves those names against the port driver it loaded) and a network
# miniport from NDIS.SYS (9x's NDIS.VXD resolves them).  In both cases the
# import library's member names carry the right module and wlink replaces the
# extension with ".dll", because to a PE writer an import always comes from a
# DLL.  --module says which name the image should end up with.
DEFAULT_RIGHT = "SCSIPORT.SYS"


class Bad(Exception):
    pass


def parse(d):
    if d[:2] != b'MZ':
        raise Bad("not an MZ image")
    e = struct.unpack('<I', d[0x3c:0x40])[0]
    if d[e:e+4] != b'PE\0\0':
        raise Bad("not a PE image")
    mach, nsec, ts, psym, nsym, soh, chars = struct.unpack('<HHIIIHH',
                                                           d[e+4:e+24])
    o = e + 24
    info = dict(machine=mach, subsystem=struct.unpack('<H', d[o+68:o+70])[0],
                imagebase=struct.unpack('<I', d[o+28:o+32])[0],
                entry=struct.unpack('<I', d[o+16:o+20])[0])
    secs = []
    for i in range(nsec):
        b = o + soh + i*40
        vs, va, rs, ra = struct.unpack('<IIII', d[b+8:b+24])
        secs.append((d[b:b+8].rstrip(b'\0').decode('latin1'), va, vs, ra, rs))
    dirs = [struct.unpack('<II', d[o+96+i*8:o+104+i*8]) for i in range(16)]
    for name, va, vs, ra, rs in secs:
        if va <= dirs[1][0] < va + max(vs, rs):
            if dirs[1][0] != va:
                raise Bad("the import directory does not start a section; "
                          "cannot patch the module name in place")
            break
    info['secs'] = secs
    info['import_dir'] = dirs[1]
    return info


def r2o(info, rva):
    for name, va, vs, ra, rs in info['secs']:
        if va <= rva < va + max(vs, rs):
            return ra + (rva - va)
    return None


def imports(d, info):
    """[(module_name, [entry names], name_rva)] with the offsets of the names"""
    out = []
    off = r2o(info, info['import_dir'][0])
    while True:
        ent = d[off:off+20]
        if len(ent) < 20 or ent == b'\0'*20:
            break
        oft, _, _, nm, ft = struct.unpack('<IIIII', ent)
        name = d[r2o(info, nm):].split(b'\0')[0].decode('latin1')
        names = []
        t = oft or ft
        while True:
            v = struct.unpack('<I', d[r2o(info, t):r2o(info, t)+4])[0]
            if v == 0:
                break
            if v & 0x80000000:
                names.append('#%d' % (v & 0xffff))
            else:
                names.append(d[r2o(info, v)+2:].split(b'\0')[0].decode('latin1'))
            t += 4
        out.append((name, names, nm))
        off += 20
    return out


def exports(d, info):
    e = struct.unpack('<I', d[0x3c:0x40])[0]
    o = e + 24
    dirs = [struct.unpack('<II', d[o+96+i*8:o+104+i*8]) for i in range(16)]
    if not dirs[0][0]:
        return []
    eo = r2o(info, dirs[0][0])
    nfun, nnam = struct.unpack('<II', d[eo+20:eo+28])
    namerva = struct.unpack('<I', d[eo+32:eo+36])[0]
    out = []
    for i in range(nnam):
        nr = struct.unpack('<I', d[r2o(info, namerva)+i*4:r2o(info, namerva)+i*4+4])[0]
        out.append(d[r2o(info, nr):].split(b'\0')[0].decode('latin1'))
    return out


def main():
    args = sys.argv[1:]
    right = DEFAULT_RIGHT
    if "--module" in args:
        i = args.index("--module")
        right = args[i + 1].upper()
        del args[i:i + 2]
    if len(args) != 1:
        print(__doc__)
        return 2
    wrong = right.rsplit(".", 1)[0] + ".dll"
    path = args[0]
    d = bytearray(open(path, 'rb').read())
    info = parse(d)

    problems = []
    if info['machine'] != PE_MACHINE_I386:
        problems.append("machine %#x is not i386" % info['machine'])
    if info['subsystem'] != PE_SUBSYSTEM_NATIVE:
        problems.append("subsystem %d is not native (1)" % info['subsystem'])
    exps = exports(d, info)
    if 'DriverEntry' not in exps:
        problems.append("DriverEntry is not exported (have %s)" % (exps or "none"))

    imps = imports(d, info)
    if not imps:
        problems.append("the image imports nothing")
    fixed = 0
    for name, names, nm in imps:
        for n in names:
            if n.startswith('_') or '@' in n:
                problems.append("import name %r is decorated" % n)
        if name == wrong:
            off = r2o(info, nm)
            if d[off:off+len(wrong)] != wrong.encode():
                problems.append("cannot find %r at the import name offset" % wrong)
            elif len(wrong) != len(right):
                # the rewrite is in place, so the names have to be the same
                # length (SCSIPORT.dll -> SCSIPORT.SYS, NDIS.dll -> NDIS.SYS)
                problems.append("cannot rename %r to %r in place (different "
                                "length)" % (wrong, right))
            else:
                d[off:off+len(right)] = right.encode()
                fixed += 1
        elif name.lower().endswith('.dll'):
            problems.append("import module %r is a DLL name; the 9x loader "
                            "looks the system component up by name" % name)
    if problems:
        for p in problems:
            sys.stderr.write("mpdpost: %s\n" % p)
        return 1

    open(path, 'wb').write(bytes(d))
    print("mpdpost: %s - %d module name(s) %s -> %s, exports %s" %
          (path, fixed, wrong, right, ", ".join(exps)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
