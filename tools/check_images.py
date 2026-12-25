#!/usr/bin/env python3
"""check_images.py - what a *loader* sees in the images this tree builds.

The build scripts check what they can (tools/build_dos.sh refuses a .SYS over
64K, because DOS silently truncates one) and tools/check_pitfalls.py refuses
an .mpd that is not a PE.  This goes a step further and reads the images back
the way DOS and the 9x loader do:

  * a .SYS *is* a device header at offset 0.  Everything DOS knows about the
    driver it knows from those first bytes: the pointer it replaces, the
    attribute word (character or block, IOCTL, open/close), the strategy and
    interrupt offsets (which have to point *into* the image), and the device
    name.  A wrong link order puts something else there and the only symptom
    is a driver that never loads;
  * the image has to end exactly where the linker's `_resident_end` label says
    it does (the .map beside it knows).  A driver that reserves memory past
    its own end at INIT hands DOS that address, so image and label drifting
    apart is a driver claiming memory that is not its own;
  * a .MPD is a PE32 (the format a 9x storage miniport really is) and a .VXD
    is an LE (the format 9x's VxD loader takes).  The two are not
    interchangeable: linking a miniport as a VxD is a mistake this pack made,
    and it fails at link time with a message about import records - but only
    if someone builds the miniport that day.

Exit code 1 if any check fails.  Images that are not built are skipped, so this
runs on a bare checkout.

    tools/check_images.py            # everything in build/
"""
import glob
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")

problems = []
notes = []
n_checked = 0


def fail(msg):
    problems.append(msg)


def read(path):
    with open(path, "rb") as f:
        return f.read()


def map_symbol(stem, symbol):
    """the address the linker gave a symbol, from the .map beside the image"""
    path = os.path.join(BUILD, stem + ".map")
    if not os.path.exists(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.split()
            if len(parts) == 2 and parts[1] == symbol:
                try:
                    return int(parts[0], 16)
                except ValueError:
                    return None
    return None


def check_sys(name, path):
    global n_checked

    n_checked += 1
    d = read(path)
    size = len(d)
    if size < 0x16:
        fail("%s: %d bytes, too small to hold a device header" % (name, size))
        return
    nxt, attr, strat, intr = struct.unpack("<IHHH", d[0:10])
    if nxt != 0xFFFFFFFF:
        fail("%s: the first four bytes are %#x, not the -1 DOS replaces"
             % (name, nxt))
    if attr == 0 or attr == 0xFFFF:
        fail("%s: attribute word %#06x looks uninitialised" % (name, attr))
    char_dev = bool(attr & 0x8000)
    if attr & 0x4000:
        pass
    elif char_dev:
        notes.append("%s: a character device without IOCTL support" % name)
    if not (0x16 <= strat < size):
        fail("%s: strategy offset %#06x is outside the %d byte image"
             % (name, strat, size))
    if not (0x16 <= intr < size):
        fail("%s: interrupt offset %#06x is outside the %d byte image"
             % (name, intr, size))
    if char_dev:
        nm = d[10:18]
        if len(nm) != 8:
            fail("%s: device name field is not 8 bytes" % name)
        elif not all(0x1F < c < 0x7F for c in nm):
            fail("%s: device name %r has non-printable characters" % (name, nm))
        else:
            notes.append("%s: %s device \"%s\"" %
                         (name, "character", nm.decode("ascii")))
    else:
        units = d[10]
        notes.append("%s: block device, %d unit(s) at load" % (name, units))
    end = map_symbol(os.path.splitext(name)[0], "_resident_end")
    if end is None:
        notes.append("%s: no .map with _resident_end (skipped that check)" % name)
    elif end + 1 != size:
        fail("%s: the image is %d bytes but _resident_end is at %#x: a driver "
             "that reserves memory past its end would claim the wrong range"
             % (name, size, end))


def check_pe(name, path, what):
    global n_checked

    n_checked += 1
    d = read(path)
    if d[:2] != b"MZ":
        fail("%s: not an MZ image" % name)
        return
    if len(d) < 0x40:
        fail("%s: too short for a DOS header" % name)
        return
    e = struct.unpack("<I", d[0x3C:0x40])[0]
    if d[e:e + 4] != b"PE\0\0":
        fail("%s: no PE header at %#x - a %s is a PE image" % (name, e, what))
        return
    machine, nsec = struct.unpack("<HH", d[e + 4:e + 8])
    notes.append("%s: PE32, %d section(s), machine %#06x" % (name, nsec, machine))


def check_le(name, path, what):
    global n_checked

    n_checked += 1
    d = read(path)
    if d[:2] != b"MZ":
        fail("%s: not an MZ image" % name)
        return
    if len(d) < 0x40:
        fail("%s: too short for a DOS header" % name)
        return
    e = struct.unpack("<I", d[0x3C:0x40])[0]
    if d[e:e + 2] != b"LE":
        fail("%s: no LE header at %#x - a %s is an LE image (a PE here is the "
             "miniport format, not the VxD one)" % (name, e, what))
        return
    notes.append("%s: LE, format level %d, %d page(s)"
                 % (name, struct.unpack("<I", d[e + 8:e + 12])[0],
                    len(d) // 4096))


def main():
    verbose = any(a in ("-v", "--verbose") for a in sys.argv[1:])
    if not os.path.isdir(BUILD):
        print("check_images: no build/ directory (nothing to check)")
        return 0
    for path in sorted(glob.glob(os.path.join(BUILD, "*.sys"))):
        name = os.path.basename(path)
        if read(path)[:2] == b"MZ":
            # a 9x driver in a .sys file (the NDIS miniport): a PE, not a
            # DOS device header
            check_pe(name, path, "9x driver")
        elif os.path.exists(os.path.join(BUILD, os.path.splitext(name)[0] + ".map")):
            check_sys(name, path)
        # anything else in build/ that ends in .sys is not ours
    for path in sorted(glob.glob(os.path.join(BUILD, "*.mpd"))):
        check_pe(os.path.basename(path), path, "9x storage miniport")
    for path in sorted(glob.glob(os.path.join(BUILD, "*.vxd"))):
        check_le(os.path.basename(path), path, "VxD")
    # build/ also holds images from earlier experiments (the VxD probes of a
    # bring-up session, say); they are checked and their notes are what -v is
    # for.  The errors are always printed.
    if verbose:
        for n in notes:
            print("  " + n)
    for p in problems:
        print("error: " + p)
    print("check_images: %d image(s) read, %d error(s)"
          % (n_checked, len(problems)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
