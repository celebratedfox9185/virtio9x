#!/usr/bin/env python3
"""dumphive.py - read a Windows 9x registry hive (SYSTEM.DAT / USER.DAT).

    tools/dumphive.py build/system.dat --key "System\\CurrentControlSet\\Services\\Class\\hdc\\0000"
    tools/dumphive.py build/system.dat --find VSCSI9X
    tools/dumphive.py build/system.dat --keys "Enum\\PCI"
    tools/dumphive.py build/system.dat --keys ""          # the root's subkeys

Why this exists: a 9x driver install is a pile of registry keys, and the only
way to see what the installer actually wrote (or what a hand written .REG is
missing) is to read the hive from the host.  The format is the same "regf"
container NT uses, except that 9x stores strings as plain bytes rather than
UTF-16 - both are handled here.

This is a read-only tool: it never writes a hive.
"""
import argparse
import struct
import sys

CELL_NK = b'nk'
CELL_VK = b'vk'


class Hive:
    def __init__(self, path):
        self.data = open(path, 'rb').read()
        if self.data[:4] != b'regf':
            raise SystemExit("%s: not a regf hive" % path)
        self.root = struct.unpack_from('<I', self.data, 0x24)[0]
        self.hivebins = self.data[0x1000:]

    # ---- low level -------------------------------------------------
    def cell(self, off):
        """Return the payload of the cell at offset `off` (relative to the
        first hbin), and its size."""
        size = struct.unpack_from('<i', self.hivebins, off)[0]
        size = -size if size < 0 else size
        return self.hivebins[off + 4:off + size]

    def _str(self, b):
        if not b:
            return ''
        if len(b) > 1 and b[1] == 0:                    # UTF-16LE
            return b.decode('utf-16-le', 'replace')
        return b.decode('latin-1', 'replace')

    def key(self, off):
        """Parse an nk cell: returns a dict."""
        c = self.cell(off)
        flags, = struct.unpack_from('<H', c, 0x02)
        nsub, = struct.unpack_from('<I', c, 0x10)
        sublist, = struct.unpack_from('<I', c, 0x14)
        nval, = struct.unpack_from('<I', c, 0x20)
        vallist, = struct.unpack_from('<I', c, 0x24)
        namelen, = struct.unpack_from('<H', c, 0x44)
        name = self._str(c[0x48:0x48 + namelen])
        return dict(off=off, name=name, nsub=nsub, sublist=sublist,
                    nval=nval, vallist=vallist, flags=flags)

    def subkeys(self, off):
        c = self.cell(off)
        nsub, = struct.unpack_from('<I', c, 0x10)
        sublist, = struct.unpack_from('<I', c, 0x14)
        if not nsub or not sublist:
            return []
        l = self.cell(sublist)
        sig = l[:2]
        out = []
        if sig in (b'lf', b'lh'):
            count, = struct.unpack_from('<H', l, 2)
            for i in range(count):
                o, = struct.unpack_from('<I', l, 4 + i * 8 + 4)
                out.append(o)
        elif sig == b'li':
            count, = struct.unpack_from('<H', l, 2)
            for i in range(count):
                o, = struct.unpack_from('<I', l, 4 + i * 4)
                out.append(o)
        else:
            # a (rare) list of lists: one level of indirection
            count, = struct.unpack_from('<H', l, 2)
            for i in range(count):
                o, = struct.unpack_from('<I', l, 4 + i * 4)
                out += self.subkeys_of(o)
        return out

    def subkeys_of(self, sublist_off):
        l = self.cell(sublist_off)
        if l[:2] not in (b'lf', b'lh', b'li'):
            return []
        count, = struct.unpack_from('<H', l, 2)
        step = 8 if l[:2] in (b'lf', b'lh') else 4
        out = []
        for i in range(count):
            o, = struct.unpack_from('<I', l, 4 + i * step + (4 if step == 8 else 0))
            out.append(o)
        return out

    def values(self, off):
        """[(name, type, data)] of an nk cell."""
        c = self.cell(off)
        nval, = struct.unpack_from('<I', c, 0x20)
        vallist, = struct.unpack_from('<I', c, 0x24)
        if not nval or not vallist:
            return []
        l = self.cell(vallist)
        out = []
        for i in range(nval):
            vo, = struct.unpack_from('<I', l, i * 4)
            v = self.cell(vo)
            namelen, = struct.unpack_from('<H', v, 0x02)
            size, = struct.unpack_from('<i', v, 0x04)
            doff, = struct.unpack_from('<I', v, 0x08)
            vtype, = struct.unpack_from('<I', v, 0x0C)
            name = self._str(v[0x14:0x14 + namelen])
            if vtype & 0x80000000 or size < 0:            # inline / small
                raw = v[0x08:0x08 + 4]
                vtype &= 0x7FFFFFFF
            else:
                raw = self.cell(doff)[:size] if doff else b''
            out.append((name, vtype, raw))
        return out

    # ---- walking ---------------------------------------------------
    def find_key(self, path):
        off = self.root
        if not path:
            return off
        for part in [p for p in path.replace('/', '\\').split('\\') if p]:
            hit = None
            for so in self.subkeys(off):
                if self.key(so)['name'].lower() == part.lower():
                    hit = so
                    break
            if hit is None:
                return None
            off = hit
        return off

    def walk(self, off=None, path=''):
        off = self.root if off is None else off
        k = self.key(off)
        yield path, k, self.values(off)
        for so in self.subkeys(off):
            sk = self.key(so)
            sub = (path + '\\' + sk['name']) if path else sk['name']
            yield from self.walk(so, sub)


def fmt(vtype, raw):
    if vtype == 4 and len(raw) >= 4:
        return 'dword:%08x' % struct.unpack_from('<I', raw, 0)[0]
    if vtype in (1, 2):
        return '"%s"' % raw.split(b'\0')[0].decode('latin-1', 'replace')
    if vtype == 7:
        if len(raw) > 1 and raw[1] == 0:
            parts = raw.decode('utf-16-le', 'replace').split('\0')
        else:
            parts = raw.decode('latin-1', 'replace').split('\0')
        return ','.join(p for p in parts if p)
    return raw.hex()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('hive')
    ap.add_argument('--key', help='print this key\'s values (backslash separated)')
    ap.add_argument('--keys', help='list the subkeys of this key')
    ap.add_argument('--find', help='search key names, value names and string data')
    ap.add_argument('--limit', type=int, default=40)
    args = ap.parse_args()

    h = Hive(args.hive)

    if args.key is not None:
        off = h.find_key(args.key)
        if off is None:
            print("no such key: %s" % args.key)
            return 1
        print("[%s]" % args.key)
        for name, vtype, raw in h.values(off):
            print('"%s"=%s' % (name, fmt(vtype, raw)))
        return 0

    if args.keys is not None:
        off = h.find_key(args.keys)
        if off is None:
            print("no such key: %s" % args.keys)
            return 1
        for so in h.subkeys(off):
            k = h.key(so)
            print("%-40s %d subkey(s), %d value(s)" %
                  (k['name'], k['nsub'], k['nval']))
        return 0

    if args.find:
        needle = args.find.lower().encode('latin-1', 'replace')
        n = 0
        for path, k, vals in h.walk():
            hit = needle in k['name'].lower().encode('latin-1', 'replace')
            if not hit:
                for name, vtype, raw in vals:
                    if needle in name.lower().encode('latin-1', 'replace') or \
                       needle in raw.lower():
                        hit = True
                        break
            if hit:
                print("[%s]" % path)
                for name, vtype, raw in vals:
                    print('   "%s"=%s' % (name, fmt(vtype, raw)))
                n += 1
                if n >= args.limit:
                    print("... (limit %d reached)" % args.limit)
                    break
        if not n:
            print("no match for %r" % args.find)
        return 0

    ap.print_help()
    return 0


if __name__ == '__main__':
    sys.exit(main())
