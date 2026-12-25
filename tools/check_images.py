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

  * what is *inside* the media is read back as well: a floppy's FAT12 root
    directory and the cluster chain behind a file, an ISO's root directory and a
    file's extent.  An image that boots is not an image that installs - the
    release that shipped `Class=SCSI` in its storage INFs (STATUS.md round 8b)
    booted nothing and installed nothing, and looked perfect from outside.  So
    the 9x media's INFs are read out of them and have to declare the class 9x
    resolves, and the setup disk has to be a setup disk.

Exit code 1 if any check fails.  Images that are not built are skipped, so this
runs on a bare checkout.

    tools/check_images.py            # everything in build/ (+ release media)
"""
import glob
import os
import re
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


# ------------------------------------------------------------- media contents --
# A boot check says a media *boots*; it says nothing about what is on it.  The
# files a user installs from are inside that FAT or that ISO, and the release
# that shipped an INF with the wrong class (STATUS.md round 8b) looked perfect
# from the outside.  So this reads the contents the way a consumer does - the
# FAT12 root directory and the cluster chain behind a file, an ISO's root
# directory and a file's extent - with no mtools and no ISO library.

REQUIRED = {
    "dos": ("VBLK.SYS", "VSCSI.SYS", "VRNG.SYS", "VIRTCON.SYS", "VNET.SYS",
            "V9PFAT.SYS", "MANIFEST.TXT"),
    "win9x": ("OEMSETUP.INF", "VSCSI9X.INF", "VBLK9X.INF", "VNET9X.INF",
              "VSCSI9X.MPD", "VBLK9X.MPD", "VNET9X.SYS", "VGPU9X.VXD",
              "VINPUT9X.VXD", "VSCON9X.VXD", "V9P9X.VXD", "VRNG9X.VXD",
              "MANIFEST.TXT"),
}
# the 9x INFs are read *out of the media* and their class is checked there:
# that is the thing that was wrong in the shipped release
CLASS_CHECK = ("OEMSETUP.INF", "VSCSI9X.INF", "VBLK9X.INF")


def fat12_root(d):
    """The root directory of a FAT12 volume: 8.3 name -> (cluster, size)."""
    bps = struct.unpack("<H", d[11:13])[0]
    reserved = struct.unpack("<H", d[14:16])[0]
    nfats = d[16]
    root_entries = struct.unpack("<H", d[17:19])[0]
    fatsz = struct.unpack("<H", d[22:24])[0]
    spc = d[13] or 1
    root_lba = reserved + nfats * fatsz
    root_secs = (root_entries * 32 + bps - 1) // bps
    out = {}
    for i in range(root_entries):
        e = d[(root_lba + i * 32 // bps) * bps + (i * 32) % bps:]
        if len(e) < 32 or e[0] == 0:
            break
        if e[0] == 0xE5 or e[11] & 0x0F == 0x0F or e[11] & 0x10:
            continue
        stem = e[0:8].decode("latin1").rstrip(" ")
        ext = e[8:11].decode("latin1").rstrip(" ")
        out[(stem + ("." + ext if ext else "")).upper()] = (
            struct.unpack("<H", e[26:28])[0], struct.unpack("<I", e[28:32])[0])
    return out, (reserved, bps, spc, root_lba + root_secs)


def fat12_read(d, entry, layout):
    """A file out of a FAT12 volume, following the cluster chain."""
    reserved, bps, spc, data_lba = layout
    cluster, size = entry
    fat = d[reserved * bps:]
    out = bytearray()
    seen = set()
    while 2 <= cluster < 0xFF8 and cluster not in seen and len(out) < size:
        seen.add(cluster)
        start = (data_lba + (cluster - 2) * spc) * bps
        out += d[start:start + spc * bps]
        off = cluster * 3 // 2
        v = fat[off] | (fat[off + 1] << 8)
        cluster = (v >> 4) if (cluster & 1) else (v & 0x0FFF)
    return bytes(out[:size])


def iso_root(d):
    """The root directory of an ISO-9660 volume: name -> (extent block, size)."""
    BLK = 2048
    rec = d[16 * BLK + 156:16 * BLK + 190]
    lba = struct.unpack("<I", rec[2:6])[0]
    size = struct.unpack("<I", rec[10:14])[0]
    out = {}
    off = 0
    while off < size:
        r = d[lba * BLK + off:lba * BLK + off + 64]
        if not r or r[0] == 0:               # padding to the next block
            off = (off // BLK + 1) * BLK
            continue
        nl = r[32]
        nm = r[33:33 + nl].decode("latin1")
        if nl and nm not in ("\x00", "\x01") and not (r[25] & 0x02):
            out[nm.split(";")[0].upper()] = (
                struct.unpack("<I", r[2:6])[0], struct.unpack("<I", r[10:14])[0])
        off += r[0]
    return out


def check_media_contents(name, path):
    """What the media actually carry, and - on the 9x side - the class every
    storage INF inside them declares."""
    global n_checked

    n_checked += 1
    side = "win9x" if "win9x" in name else "dos"
    d = read(path)
    if name.endswith(".img"):
        entries, layout = fat12_root(d)
        # a closure per file: the chain walk needs the volume's layout
        reader = lambda n: fat12_read(d, entries[n], layout)   # noqa: E731
    else:
        BLK = 2048
        entries = iso_root(d)
        reader = lambda n: d[entries[n][0] * BLK:][:entries[n][1]]  # noqa: E731
    missing = [r for r in REQUIRED[side] if r.upper() not in entries]
    if missing:
        fail("%s: does not carry %s" % (name, ", ".join(missing)))
    if side != "win9x":
        return
    for f in CLASS_CHECK:
        if f.upper() not in entries:
            continue
        text = reader(f.upper()).decode("latin1")
        m = re.search(r"(?mi)^\s*Class\s*=\s*(\S+)", text)
        if not m or m.group(1).strip().lower() != "scsiadapter":
            fail("%s: the %s inside it says Class=%s"
                 % (name, f, m.group(1) if m else "?"))
        if f.upper() == "OEMSETUP.INF" and \
                not re.search(r'Signature\s*=\s*"\$Windows 95\$"', text, re.I):
            fail("%s: its OEMSETUP.INF is not a setup disk "
                 "(no $Windows 95$ signature)" % name)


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
        n = os.path.basename(path)
        check_floppy(n, path)
        if n.startswith("virtio9x-"):
            check_media_contents(n, path)
    for path in sorted(glob.glob(os.path.join(rel, "*.iso"))):
        n = os.path.basename(path)
        check_iso(n, path)
        if n.startswith("virtio9x-"):
            check_media_contents(n, path)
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
