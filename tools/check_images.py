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
    if someone builds the miniport that day;
  * the media the release ships (build/release/*.img, *.iso) are read the way
    a BIOS reads them: a floppy's boot record and BPB, and an El Torito chain
    dereferenced end to end.  Every mistake available there is silent - the
    first bootable CD this tree made had the boot system identifier one byte
    early, the catalog pointer one byte late and the boot image's load block
    four times too far into the disc - so they are checked and not assumed.

Exit code 1 if any check fails.  Images that are not built are skipped, so this
runs on a bare checkout.

    tools/check_images.py            # everything in build/ (+ release media)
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


def check_floppy(name, path):
    """A floppy image is read by a *BIOS*, and the first 512 bytes are what
    it reads: a jump into the boot code (or a FAT boot record without one),
    the BPB, and the 0x55AA the BIOS insists on.  This is also where a size
    that is not a 1.44 MB floppy is caught (the archive says it is one)."""
    global n_checked

    n_checked += 1
    d = read(path)
    if len(d) % 512:
        fail("%s: %d bytes is not a whole number of 512 byte sectors"
             % (name, len(d)))
        return
    if len(d) != 1474560:
        fail("%s: %d bytes - not a 1.44 MB floppy (1474560)" % (name, len(d)))
    if d[0x1FE:0x200] != b"\x55\xAA":
        fail("%s: no 0x55AA at 0x1FE: a BIOS will refuse this as a boot "
             "device" % name)
    bps = struct.unpack("<H", d[11:13])[0]
    if bps != 512:
        fail("%s: BPB says %d bytes per sector" % (name, bps))
    total = struct.unpack("<H", d[19:21])[0]
    if total * bps != len(d) and struct.unpack("<I", d[32:36])[0] * bps != len(d):
        fail("%s: the BPB's sector count does not add up to the file size"
             % name)
    if d[0] not in (0xEB, 0xE9):
        notes.append("%s: no boot jump at offset 0 (not bootable)" % name)
    else:
        # a jump at 0 says the boot record *could* be booted; whether the
        # image is really a boot floppy is what booting it measures
        notes.append("%s: FAT boot record (jump at 0), %d sectors, OEM %r"
                     % (name, total or struct.unpack("<I", d[32:36])[0],
                        d[3:11]))


def check_iso(name, path):
    """An ISO-9660 image, read the way a BIOS reads it: the primary volume
    descriptor at sector 16, and - if the boot record descriptor is at 17 -
    the El Torito catalog.  The two ways to get an El Torito image wrong are
    both silent: the boot system identifier lives at offset 7 of the boot
    record descriptor (not 8) and the catalog pointer at offset 71 (not 72),
    and the catalog's load RBA is the image's *CD block number*.  Each of
    those produces an image that every tool reads happily and no machine
    boots, so they are checked here."""
    global n_checked

    n_checked += 1
    d = read(path)
    BLK = 2048
    if len(d) % BLK or len(d) < 18 * BLK:
        fail("%s: %d bytes is not a whole number of 2048 byte blocks"
             % (name, len(d)))
        return
    pvd = d[16 * BLK:17 * BLK]
    if pvd[0] != 1 or pvd[1:6] != b"CD001":
        fail("%s: no primary volume descriptor at sector 16" % name)
        return
    vol = pvd[40:72].decode("ascii", "replace").strip()
    if struct.unpack("<H", pvd[128:130])[0] != BLK:
        fail("%s: the volume's logical block size is not 2048" % name)
    brvd = d[17 * BLK:18 * BLK]
    if brvd[0] != 0 or brvd[1:6] != b"CD001" or \
            brvd[7:39] != b"EL TORITO SPECIFICATION".ljust(32, b"\x00"):
        notes.append("%s: volume %r, a data CD (no El Torito boot record)"
                     % (name, vol))
        return
    cat_lba = struct.unpack("<I", brvd[71:75])[0]
    if not (16 < cat_lba < len(d) // BLK):
        fail("%s: the boot catalog pointer %d is outside the image"
             % (name, cat_lba))
        return
    cat = d[cat_lba * BLK:(cat_lba + 1) * BLK]
    if cat[0] != 1 or cat[1] != 0 or cat[0x1E] != 0x55 or cat[0x1F] != 0xAA:
        fail("%s: the boot catalog's validation entry is not one" % name)
        return
    de = cat[0x20:0x40]
    if de[0] != 0x88:
        fail("%s: the boot catalog's first entry is not bootable (0x%02x)"
             % (name, de[0]))
        return
    boot_lba = struct.unpack("<I", de[8:12])[0]
    media = de[1]
    if media in (1, 2, 3):
        # floppy emulation: the image is a floppy, so the load RBA is its
        # block in the ISO and the entry loads one sector (the boot sector)
        if not (16 < boot_lba < len(d) // BLK):
            fail("%s: the boot image LBA %d is outside the image (media %d)"
                 % (name, boot_lba, media))
            return
        if struct.unpack("<H", de[6:8])[0] < 1:
            fail("%s: a floppy emulation entry with no sectors to load" % name)
        notes.append("%s: volume %r, El Torito, floppy emulation (media %d), "
                     "boot image at block %d, catalog at %d"
                     % (name, vol, media, boot_lba, cat_lba))
    else:
        notes.append("%s: volume %r, El Torito, media type %d, boot image at "
                     "block %d" % (name, vol, media, boot_lba))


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
    # The media the release packs (tools/make_release.sh -> tools/mkmedia.py).
    # Nothing else in build/ ends in .iso; a stray .img there is a test image
    # (a 4Kn disk, a FAT volume) and not a floppy, so only the release ones
    # are read.
    rel = os.path.join(BUILD, "release")
    for path in sorted(glob.glob(os.path.join(rel, "*.img"))):
        check_floppy(os.path.basename(path), path)
    for path in sorted(glob.glob(os.path.join(rel, "*.iso"))):
        check_iso(os.path.basename(path), path)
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
