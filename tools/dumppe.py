#!/usr/bin/env python3
"""dumppe.py FILE... - summarise a PE image (the format of a 9x .MPD miniport).

    tools/dumppe.py build/vscsi9x.mpd

Prints what the 9x loader and a reviewer care about: the machine, the
subsystem, the entry point, the exported names, the imported module and the
imported names (which must be *undecorated* - ScsiPortInitialize, not
_ScsiPortInitialize@16 - because SCSIPORT.PDR resolves them by name).
"""
import struct
import sys


def parse(d):
    e = struct.unpack('<I', d[0x3c:0x40])[0]
    if d[e:e+2] != b'PE':
        raise SystemExit("not a PE image")
    mach, nsec, ts, psym, nsym, soh, chars = struct.unpack('<HHIIIHH', d[e+4:e+24])
    o = e + 24
    nopt = None
    imgbase = struct.unpack('<I', d[o+28:o+32])[0]
    entry = struct.unpack('<I', d[o+16:o+20])[0]
    subsys = struct.unpack('<H', d[o+68:o+70])[0]
    secs = []
    for i in range(nsec):
        b = o + soh + i*40
        name = d[b:b+8].rstrip(b'\0').decode('latin1')
        vs, va, rs, ra = struct.unpack('<IIII', d[b+8:b+24])
        secs.append((name, va, vs, ra, rs))
    def r2o(rva):
        for name, va, vs, ra, rs in secs:
            if va <= rva < va + max(vs, rs):
                return ra + (rva - va)
        return None
    dirs = [struct.unpack('<II', d[o+96+i*8:o+104+i*8]) for i in range(16)]
    imps = []
    if dirs[1][0]:
        off = r2o(dirs[1][0])
        while True:
            ent = d[off:off+20]
            if len(ent) < 20 or ent == b'\0'*20:
                break
            oft, _, _, nm, ft = struct.unpack('<IIIII', ent)
            dll = d[r2o(nm):].split(b'\0')[0].decode('latin1')
            names = []
            t = oft or ft
            while True:
                v = struct.unpack('<I', d[r2o(t):r2o(t)+4])[0]
                if v == 0:
                    break
                if v & 0x80000000:
                    names.append('#%d' % (v & 0xffff))
                else:
                    names.append(d[r2o(v)+2:].split(b'\0')[0].decode('latin1'))
                t += 4
            imps.append((dll, names))
            off += 20
    exps = []
    if dirs[0][0]:
        eo = r2o(dirs[0][0])
        nfun, nnam = struct.unpack('<II', d[eo+20:eo+28])
        namerva = struct.unpack('<I', d[eo+32:eo+36])[0]
        for i in range(nnam):
            nr = struct.unpack('<I', d[r2o(namerva)+i*4:r2o(namerva)+i*4+4])[0]
            exps.append(d[r2o(nr):].split(b'\0')[0].decode('latin1'))
    return dict(machine=mach, subsystem=subsys, imagebase=imgbase, entry=entry,
                sections=[s[0] for s in secs], imports=imps, exports=exps,
                nreloc=dirs[5][1])


def check(path, expect_module=None, allow_no_imports=False):
    """The properties a 9x miniport PE must have.  Returns a list of problems."""
    d = open(path, 'rb').read()
    i = parse(d)
    bad = []
    if i['machine'] != 0x14c:
        bad.append("machine %#x is not i386" % i['machine'])
    if i['subsystem'] != 1:
        bad.append("subsystem %d is not native (1)" % i['subsystem'])
    if i['imagebase'] != 0x10000:
        bad.append("image base %#x is not 0x10000" % i['imagebase'])
    if 'DriverEntry' not in i['exports']:
        bad.append("DriverEntry is not exported (exports %s)" %
                   (i['exports'] or "none"))
    if not i['imports'] and not allow_no_imports:
        bad.append("the image imports nothing")
    for dll, names in i['imports']:
        if dll.lower().endswith('.dll'):
            bad.append("import module %r looks like a Windows DLL; IOS "
                       "looks the 9x port driver up by name" % dll)
        if expect_module and dll != expect_module:
            bad.append("import module %r, expected %r" % (dll, expect_module))
        for n in names:
            if n.startswith('_') or '@' in n:
                bad.append("import name %r is decorated" % n)
    return bad


def main():
    args = sys.argv[1:]
    chk = None
    for a in list(args):
        if a == '--check':
            chk = True
            args.remove(a)
        elif a == '--allow-no-imports':
            args.remove(a)
            args.append('__ALLOW_NO_IMPORTS__')
    allow = '__ALLOW_NO_IMPORTS__' in args
    if allow:
        args.remove('__ALLOW_NO_IMPORTS__')
    if chk is not None:
        rc = 0
        for path in args:
            bad = check(path, allow_no_imports=allow)
            for b in bad:
                sys.stderr.write("dumppe: %s: %s\n" % (path, b))
            print("dumppe --check: %s: %s" %
                  (path, "ok" if not bad else "%d problem(s)" % len(bad)))
            rc |= 1 if bad else 0
        return rc
    for path in args:
        d = open(path, 'rb').read()
        i = parse(d)
        print("== %s (%d bytes)" % (path, len(d)))
        print("   machine %#x  subsystem %d  image base %#x  entry %#x" %
              (i['machine'], i['subsystem'], i['imagebase'], i['entry']))
        print("   sections: %s" % " ".join(i['sections']))
        print("   exports : %s" % ", ".join(i['exports']) or "(none)")
        for dll, names in i['imports']:
            print("   imports from %s:" % dll)
            for n in names:
                print("       %s" % n)
        dec = [n for _, ns in i['imports'] for n in ns if n.startswith('_') or '@' in n]
        if dec:
            print("   !! decorated import names: %s" % ", ".join(dec))
    return 0


if __name__ == '__main__':
    sys.exit(main())
