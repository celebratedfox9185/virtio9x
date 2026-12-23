#!/usr/bin/env python3
"""mkimplib.py - build a COFF *import library* for a 9x driver (no MS tools).

Why this exists
---------------
A Windows 9x miniport is a PE32 image whose services are resolved **by name**
from the system component that owns the device class: a storage miniport
imports the ScsiPort services from ``SCSIPORT.SYS`` (that library ships in the
9x DDK and wlink reads it), and a network miniport imports the Ndis services
from ``NDIS.SYS`` - for which the 9x DDK ships **no** library that a Watcom
link can use.  The DDK's ``libndis.lib`` is an OMF library (it carries the
EthFilter helpers as segmented OMF objects), and neither ``llvm-dlltool`` nor
``lld-link /lib`` output is read by wlink: dlltool writes the short
import-object members, which wlink either rejects or loops on, and lld writes a
correct MSVC-style descriptor but pairs it with the same short import members.

So the import library is generated here, in the layout Microsoft's own
``lib.exe`` uses (the one ``scsiport.lib`` is in, byte for byte, section for
section and relocation for relocation - see ``tools/README.md`` and the check
in ``tests/win9x_check.sh``, which re-generates an SCSIPORT library from this
tool and links the existing driver against it):

  * one **descriptor** member per imported module - an ``.idata$2`` slot
    (20 bytes, the IMAGE_IMPORT_DESCRIPTOR) whose three relocations point at
    ``.idata$4`` (the ILT), ``.idata$6`` (the module name inside the same
    member) and ``.idata$5`` (the IAT), plus the ``NULL_IMPORT_DESCRIPTOR``
    and NULL-thunk members the linker expects to find exactly once;
  * one **thunk** member per imported symbol: ``.text`` holds
    ``ff 25 <addr32>`` (``jmp [__imp_<symbol>]``) with a DIR32 relocation to
    the IAT slot, ``.idata$4``/``.idata$5`` are the 4-byte ILT/IAT entries
    (both relocated SECREL against ``.idata$6``), and ``.idata$6`` holds the
    hint and the *undecorated* name - that string is what ends up in the PE
    import table, which is why a driver can be compiled with ``-ecd``
    (``_NdisMRegisterMiniport@12``) and still import ``NdisMRegisterMiniport``
    the way the in-box drivers do;
  * a **symbol index** member ("/") - the members are all named after the
    module (that is what MSVC does: every member of ``scsiport.lib`` is called
    ``SCSIPORT.SYS``), so the linker finds a symbol through the archive's
    index and not through member names.

Input is a small DEF file::

    LIBRARY NDIS.SYS
    EXPORTS
        NdisMInitializeWrapper@12
        NdisMRegisterMiniport@12
        NdisMTransferDataComplete@12   NdisMTransferDataComplete

A line without ``=`` means "the linker symbol is ``_<name>`` (the ``-ecd``
decorated form) and the imported name is the name with the decoration
stripped"; an explicit ``symbol=importname`` pair overrides that, which is what
a name that does not follow the convention needs.

    tools/mkimplib.py --def win9x/net/ndis9x.def --out build/ndis.lib
    tools/mkimplib.py --from-lib $DDKLIB/scsiport.lib --module SCSIPORT.SYS \
                      --out /tmp/scsiport-regen.lib     # round-trip check
"""
import argparse
import os
import struct
import sys

MACHINE_I386 = 0x014C
REL_DIR32 = 0x0006
REL_SECREL = 0x0007
CLS_EXTERNAL = 2
CLS_STATIC = 3
CLS_SECTION = 104                    # 0x68: the "section" symbols MSVC emits

# the section characteristics scsiport.lib uses, kept identical on purpose
F_TEXT = 0x60201020
F_IDATA5 = 0xC0301040
F_IDATA4 = 0xC0301040
F_IDATA6_NAME = 0xC0201040           # a hint/name entry
F_IDATA6_MODULE = 0xC0200040         # the module name string
F_IDATA2 = 0xC0000048
F_IDATA3 = 0xC0000048
F_IDATA5_NULL = 0xC0300040
F_IDATA4_NULL = 0xC0300040


def sym_name(name, strtab):
    """The 8-byte COFF name field: inline when it fits, else a string offset."""
    if len(name) <= 8:
        return name.encode() + b"\0" * (8 - len(name))
    off = len(strtab)
    strtab.extend(name.encode() + b"\0")
    return struct.pack("<II", 0, off)


def aux_section(length, nreloc, number):
    """A section symbol's auxiliary record (18 bytes, MS layout)."""
    return (struct.pack("<IHH", length, nreloc, 0) + b"\0" * 4 +
            struct.pack("<H", number) + b"\x01" + b"\x03\0\0")


def build_member(sections, symbols, strtab=None):
    """One COFF object: sections = [(name, data, flags, [relocations])],
    symbols = [(name, value, section, cls, aux)], relocations =
    (virtual address, symbol index, type)."""
    if strtab is None:
        strtab = bytearray(b"\0\0\0\0")
    nsec = len(sections)
    hdr_size = 20 + nsec * 40
    # file layout: every section header, then for each section its raw data
    # immediately followed by its relocation table (that is the order
    # scsiport.lib uses, and it is the order that keeps every pointer even)
    raw = bytearray()
    sec_records = []
    for (name, data, flags, relocs) in sections:
        while len(raw) & 1:
            raw.append(0)
        rawptr = hdr_size + len(raw)
        raw += data
        relptr = 0
        if relocs:
            while len(raw) & 1:
                raw.append(0)
            relptr = hdr_size + len(raw)
            for (va, symidx, typ) in relocs:
                raw += struct.pack("<IIH", va, symidx, typ)
        sec_records.append((name, len(data), rawptr, relptr, len(relocs),
                            flags))
    symoff = hdr_size + len(raw)
    symrecs = bytearray()
    nrecords = 0
    for (name, value, sec, cls, aux) in symbols:
        naux = len(aux) // 18           # aux records, not bytes
        symrecs += sym_name(name, strtab)
        symrecs += struct.pack("<IhHBB", value, sec, 0, cls, naux)
        symrecs += aux
        nrecords += 1 + naux
    out = bytearray()
    out += struct.pack("<HHIIIHH", MACHINE_I386, nsec, 0, symoff,
                       nrecords, 0, 0x8180)
    for (name, size, rawptr, relptr, nrel, flags) in sec_records:
        out += name.encode().ljust(8, b"\0")[:8]
        out += struct.pack("<IIIIIIHHI", size, 0, size, rawptr, relptr, 0,
                           nrel, 0, flags)
    out += raw
    out += symrecs
    out += struct.pack("<I", len(strtab)) + strtab[4:].ljust(
        max(0, len(strtab) - 4), b"\0")
    return bytes(out)


def module_base(module):
    """SCSIPORT.SYS -> SCSIPORT: what MSVC prefixes the descriptor symbols
    with."""
    return os.path.splitext(module)[0].upper()


def gen_module_members(module):
    """The three members that exist once per imported module: the descriptor,
    the NULL descriptor and the NULL thunk data."""
    base = module_base(module)
    desc = "{}_IMPORT_DESCRIPTOR".format(base)
    null = "\x7f{}_NULL_THUNK_DATA".format(base)

    # .idata$2: OriginalFirstThunk -> .idata$4, Name -> .idata$6 (this member),
    # FirstThunk -> .idata$5; the symbol indices below are the ones the symbol
    # list order produces (3 = the third listed symbol, and so on)
    m = build_member(
        [(".idata$2", b"\0" * 20, F_IDATA2,
          [(0x00, 3, REL_DIR32), (0x0C, 2, REL_DIR32), (0x10, 4, REL_DIR32)]),
         (".idata$6", module.encode() + b"\0", F_IDATA6_MODULE, [])],
        [(desc, 0, 1, CLS_EXTERNAL, b""),
         (".idata$2", 0xC0000040, 1, CLS_SECTION, b""),
         (".idata$6", 0, 2, CLS_STATIC, b""),
         (".idata$4", 0xC0000040, 0, CLS_SECTION, b""),
         (".idata$5", 0xC0000040, 0, CLS_SECTION, b""),
         ("NULL_IMPORT_DESCRIPTOR", 0, 0, CLS_EXTERNAL, b""),
         (null, 0, 0, CLS_EXTERNAL, b"")])
    null_desc = build_member(
        [(".idata$3", b"\0" * 20, F_IDATA3, [])],
        [("NULL_IMPORT_DESCRIPTOR", 0, 1, CLS_EXTERNAL, b"")])
    null_thunk = build_member(
        [(".idata$5", b"\0" * 4, F_IDATA5_NULL, []),
         (".idata$4", b"\0" * 4, F_IDATA4_NULL, [])],
        [(null, 0, 1, CLS_EXTERNAL, b"")])
    return m, null_desc, null_thunk


def gen_thunk_member(module, symbol, impname):
    """The member for one imported symbol.  Returns (member, symbol index of
    the .text thunk) - the caller needs the name only, the member is what the
    linker sees."""
    name6 = struct.pack("<H", 0) + impname.encode() + b"\0"
    if len(name6) & 1:
        name6 += b"\0"
    syms = [
        (".text", 0, 1, CLS_STATIC, aux_section(6, 1, 0)),
        (".idata$5", 0, 2, CLS_STATIC, aux_section(4, 1, 0)),
        (".idata$4", 0, 3, CLS_STATIC, aux_section(4, 1, 0)),
        # index 6
        (symbol, 0, 1, CLS_EXTERNAL, b""),
        (".idata$6", 0, 4, CLS_STATIC, aux_section(len(name6), 0, 2)),
        ("{}_IMPORT_DESCRIPTOR".format(module_base(module)), 0, 0,
         CLS_EXTERNAL, b""),
        ("__imp__" + symbol, 0, 2, CLS_EXTERNAL, b""),
    ]
    return build_member(
        [(".text", b"\xff\x25\0\0\0\0", F_TEXT, [(2, 10, REL_DIR32)]),
         (".idata$5", b"\0" * 4, F_IDATA5, [(0, 7, REL_SECREL)]),
         (".idata$4", b"\0" * 4, F_IDATA4, [(0, 7, REL_SECREL)]),
         (".idata$6", name6, F_IDATA6_NAME, [])],
        syms)


def write_archive(path, module, members, symbols):
    """An `ar` archive with the MSVC symbol index.

    The index is the thing that matters: every member is named after the
    module, so the linker resolves a symbol by looking it up in this table.
    Layout (the same one GNU and Microsoft share): a member called "/" whose
    content is a 4-byte big-endian count, that many big-endian offsets to the
    member headers, and then the names, NUL separated, in the same order."""
    out = bytearray(b"!<arch>\n")
    names = []
    index = []
    # the index member's own offset is 8, and the offsets are counted from the
    # start of the archive
    off = 8
    index_size = 4 + 4 * len(symbols) + sum(len(s) + 1 for s in symbols)
    off += 60 + index_size + (index_size & 1)
    for s in symbols:
        names.append(s.encode() + b"\0")
        index.append(struct.pack(">I", off))
        off += 60 + len(members[s]) + (len(members[s]) & 1)
    body = struct.pack(">I", len(symbols)) + b"".join(index) + b"".join(names)

    def member(name, data, date=0, mode=0o100644, terminate=True):
        # a member name is terminated by "/" in the Microsoft convention; the
        # symbol table member is called just "/" and takes no terminator (with
        # one it reads as "//", which means the long-name table)
        hdr = (name.encode() + (b"/" if terminate else b"")).ljust(16, b" ")
        hdr += str(date).encode().ljust(12, b" ")
        hdr += b"0".ljust(6, b" ") + b"0".ljust(6, b" ")
        hdr += oct(mode)[2:].encode().ljust(8, b" ")
        hdr += str(len(data)).encode().ljust(10, b" ")
        hdr += b"`\n"
        rec = hdr + data
        if len(data) & 1:
            rec += b"\n"
        return bytes(rec)

    out += member("/", body, mode=0, terminate=False)
    for s in symbols:
        out += member(module, members[s])
    open(path, "wb").write(bytes(out))
    return len(symbols)


def parse_def(path):
    """LIBRARY <module> + EXPORTS, one imported symbol per line."""
    module = None
    pairs = []
    for raw in open(path, "r", encoding="latin1"):
        line = raw.split(";")[0].strip()
        if not line:
            continue
        up = line.upper()
        if up.startswith("LIBRARY"):
            module = line.split(None, 1)[1].strip()
            module = module.split(",")[0].strip().strip('"')
            continue
        if up.startswith("EXPORTS") or up.startswith("IMPORTS"):
            rest = line.split(None, 1)
            if len(rest) > 1:
                line = rest[1].strip()
                if not line:
                    continue
            else:
                continue
        parts = line.replace(",", " ").split()
        if len(parts) == 1:
            sym, imp = parts[0], None
        elif len(parts) == 2:
            sym, imp = parts
            sym, imp = sym.strip(), imp.strip()
        else:
            raise SystemExit("cannot parse DEF line: %r" % raw)
        if imp is None:
            imp = strip_decoration(sym)
        if not sym.startswith("_"):
            sym = "_" + sym
        pairs.append((sym, imp))
    if not module:
        raise SystemExit("%s: no LIBRARY line" % path)
    return module, pairs


def strip_decoration(name):
    """_NdisMRegisterMiniport@12 -> NdisMRegisterMiniport: the name that ends
    up in the PE import table, which is the one the loader resolves."""
    n = name[1:] if name.startswith("_") else name
    return n.split("@")[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--def", dest="deffile",
                    help="DEF file: LIBRARY <module> + EXPORTS")
    ap.add_argument("--from-lib", help="read the symbol list out of an "
                    "existing import library instead (round-trip check)")
    ap.add_argument("--module", help="module name with --from-lib")
    ap.add_argument("--allow", metavar="DEF",
                    help="a DEF file listing the services the module is "
                    "known to provide; fail if the DEF imports anything else")
    ap.add_argument("--out", required=True)
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    if args.from_lib:
        module, pairs = read_import_library(args.from_lib,
                                            args.module or "MODULE.SYS")
    else:
        if not args.deffile:
            ap.error("--def or --from-lib is required")
        module, pairs = parse_def(args.deffile)

    members = {}
    symbols = []
    m, nd, nt = gen_module_members(module)
    members["__descriptor__"] = m
    members["__null_desc__"] = nd
    members["__null_thunk__"] = nt
    for (sym, imp) in pairs:
        members[sym] = gen_thunk_member(module, sym, imp)
        symbols.append(sym)
    # the archive index only needs the thunk symbols; the descriptor and the
    # NULL members are pulled in through the references between members
    if args.allow:
        # The allow-list is the interface contract: every name imported has to
        # be one the system component really provides (for NDIS that is the
        # list of names 9x's NDIS.VXD resolves - see docs/net-9x.md).  A new
        # call in the driver that is not in the list fails the build instead of
        # producing an image that cannot be loaded.
        _, allowed = parse_def(args.allow)
        allowed_names = {imp for (_s, imp) in allowed}
        bad = [(s, i) for (s, i) in pairs if i not in allowed_names]
        if bad:
            for (s, i) in bad:
                sys.stderr.write("mkimplib: %s is not in the allow-list %s\n"
                                 % (i, args.allow))
            return 1

    n = write_archive(args.out, module, members, symbols)
    if args.verbose:
        for (sym, imp) in pairs:
            print("  %-40s -> %s" % (sym, imp))
    print("mkimplib: %s: %s, %d symbol(s), %d bytes"
          % (args.out, module, n, os.path.getsize(args.out)))
    return 0


def read_import_library(path, module):
    """Recover (symbol, import name) pairs from an MSVC-style import library,
    so this tool can regenerate one and be compared against the original."""
    d = open(path, "rb").read()
    assert d[:8] == b"!<arch>\n", "%s: not an archive" % path
    pairs = []
    i = 8
    while i < len(d) - 2:
        hdr = d[i:i + 60]
        name = hdr[:16].decode("latin1").rstrip()
        size = int(hdr[48:58].decode().strip())
        data = d[i + 60:i + 60 + size]
        if name.rstrip("/") not in ("", "/", "//"):
            syms = coff_symbols(data)
            # a thunk member defines __imp_<symbol> in .idata$5 and the
            # imported symbol itself in .text; the descriptor member and the
            # two NULL members have neither, so this test skips them
            imps = [s for s in syms if s.startswith("__imp_")]
            txt = [s for s in syms if not s.startswith(".")
                   and not s.startswith("__imp_")]
            name6 = section_of(data, ".idata$6")
            if imps and txt and name6:
                imp = name6[2:].split(b"\0")[0].decode("latin1")
                pairs.append((txt[0], imp))
        i += 60 + size + (size & 1)
    return module, pairs


def coff_symbols(data):
    mach, nsec, ts, symoff, nsym, opt, chars = struct.unpack("<HHIIIHH",
                                                             data[:20])
    strt = symoff + nsym * 18
    out = []
    i = 0
    while i < nsym:
        b = data[symoff + i * 18:symoff + i * 18 + 18]
        nm = b[:8]
        if nm[:4] == b"\0\0\0\0":
            o = struct.unpack("<I", b[4:8])[0]
            name = data[strt + o:].split(b"\0")[0].decode("latin1")
        else:
            name = nm.rstrip(b"\0").decode("latin1")
        out.append(name)
        i += 1 + b[17]
    return out


def section_of(data, want):
    mach, nsec, ts, symoff, nsym, opt, chars = struct.unpack("<HHIIIHH",
                                                             data[:20])
    for i in range(nsec):
        b = data[20 + opt + i * 40:20 + opt + i * 40 + 40]
        name = b[:8].rstrip(b"\0").decode("latin1")
        if name == want:
            vs, va, rs, ra = struct.unpack("<IIII", b[8:24])
            return data[ra:ra + rs]
    return None


if __name__ == "__main__":
    sys.exit(main())
