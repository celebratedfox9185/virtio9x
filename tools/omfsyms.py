#!/usr/bin/env python3
"""omfsyms.py OBJ... - what a set of Watcom (OMF) objects still needs.

    tools/omfsyms.py build/w9x-vnet9x.obj build/w9x-vnet32.obj

Prints the symbols that are referenced but not defined by any of the objects,
one per line, with their names exactly as the object spells them (the stdcall
forms, `_NdisMRegisterMiniport@12`, because those are the names the linker has
to resolve).  `--external-only` filters the list to the ones with a known
external prefix (the default is everything still undefined, which is what the
9x build wants: there is no C run time in these images, so an undefined symbol
that is not an imported service is a mistake).

Why it parses `dmpobj` output instead of the OMF itself: Watcom's own dumper
already separates the two records that matter, and it does so reliably -

    PUBDEF386(91)  ...   a symbol this object defines
    EXTDEF(8c)     ...   a symbol this object references (or defines, if the
                         record is prefixed with `static`, which is how a
                         file-scope C function comes out)

so "defined" is the union of PUBDEF and `static EXTDEF`, and "needed" is the
extended records minus that.
"""
import re
import subprocess
import sys
import os

DMPOBJ = os.path.join(os.environ.get("WATCOM", os.path.expanduser("~/tools/ow")),
                      "binl", "dmpobj")

# PUBDEF entries carry an address (`00000000h - '_name@0'`) and EXTDEF
# entries an index (`1 - '_name@4'`), so both spellings have to match.
SYM_LINE = re.compile(r"^\s*(?:[0-9A-Fa-f]+h|[0-9]+) - '([^']+)'")


def symbols(obj, dmpobj=DMPOBJ):
    """(defined, referenced) as two sets, exactly as the object spells them."""
    out = subprocess.run([dmpobj, obj], capture_output=True, text=True)
    if out.returncode != 0:
        raise SystemExit("omfsyms: %s: dmpobj failed: %s"
                         % (obj, out.stderr.strip()))
    defined = set()
    referenced = set()
    mode = None
    for line in out.stdout.splitlines():
        s = line.strip()
        if s.startswith("static EXTDEF"):
            mode = "static"
            continue
        if s.startswith("EXTDEF"):
            mode = "extern"
            continue
        if s.startswith("PUBDEF"):
            mode = "public"
            continue
        if s.startswith(("LEDATA", "LIDATA", "FIXUPP", "COMENT", "THEADR",
                         "LNAMES", "SEGDEF", "GRPDEF", "MODEND", "LINNUM",
                         "BINA", "BINB")):
            mode = None
            continue
        if mode:
            m = SYM_LINE.match(line)
            if m:
                if mode == "public" or mode == "static":
                    defined.add(m.group(1))
                else:
                    referenced.add(m.group(1))
    return defined, referenced


def main():
    args = []
    external_only = False
    for a in sys.argv[1:]:
        if a == "--external-only":
            external_only = True
        else:
            args.append(a)
    if not args:
        print(__doc__)
        return 2
    defined = set()
    needed = set()
    for obj in args:
        d, r = symbols(obj)
        defined |= d
        needed |= r
    missing = sorted(needed - defined)
    if external_only:
        missing = [m for m in missing if re.match(r"^_(Ndis|Eth|ScsiPort)", m)]
    for m in missing:
        print(m)
    return 0


if __name__ == "__main__":
    sys.exit(main())
