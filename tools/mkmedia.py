#!/usr/bin/env python3
"""mkmedia.py - the floppy and CD images the release also ships.

A `tar.zst` and a `zip` are what a *build* wants.  What an *install* wants is
media: something a VM can be given with one flag (`-fda`, `-cdrom`) and a real
machine can be written to a floppy or burned to a CD.  This builds those, one
pair per guest:

    virtio9x-dos-<ver>-floppy.img    1.44 MB, bootable FreeDOS, drivers on it
    virtio9x-dos-<ver>.iso           bootable CD (El Torito, the floppy is the
                                     boot image), same files plus the docs
    virtio9x-win9x-<ver>-floppy.img  1.44 MB FAT, the VxDs and INFs
    virtio9x-win9x-<ver>.iso         the same, plus the docs

Neither image is built by shelling out to genisoimage/xorriso/mkisofs: they are
not installed everywhere (this machine has none of them), and the ISO this
project already uses in its CD-ROM test (`tests/dos_harness.py: make_iso`) is
built in Python for the same reason.  This is the same idea, grown up: a real
ISO-9660 (level 2) image with subdirectories and, optionally, an El Torito
boot catalog.  The floppy side does use mtools, because a FAT12 boot sector is
not something to reimplement and mtools is already a build dependency.

    tools/mkmedia.py floppy --side dos   --stage DIR --out FILE --version V
    tools/mkmedia.py iso    --side win9x --stage DIR --out FILE --version V

`--stage` is the directory `tools/make_release.sh` packed (the file names in it
are already the ones the documentation uses).  For the ISO, `docs/` under the
stage becomes `DOCS/` on the medium.

The DOS floppy is bootable - it carries the FreeDOS kernel and shell out of the
image in `$FD_BOOT` and a `FDCONFIG.SYS` that loads the drivers - so `qemu
-fda virtio9x-dos-<ver>-floppy.img` boots a DOS whose drivers are already
there.  The 9x floppy is a plain data floppy: 98 cannot boot from one, so its
job is to carry the files into a guest.
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time

BLK = 2048                      # a CD's logical block, and ISO9660's
SEC = 512


def _fixed_time():
    """The timestamp every entry in both images carries.

    The same reason make_release.sh uses a fixed stamp: two builds of one
    commit should be byte-identical, and a date from the clock is not.  A
    caller that knows the right date (make_release.sh uses the commit's) sets
    `SOURCE_DATE_EPOCH`, which is also the variable the reproducible-builds
    convention defines - and mtools honours it too, so the floppy it writes
    gets the same date as the CD without being told twice.
    """
    epoch = os.environ.get("SOURCE_DATE_EPOCH", "")
    if epoch.isdigit():
        return time.gmtime(int(epoch))[:6]
    return (2000, 1, 1, 0, 0, 0)


FIXED = _fixed_time()
# The FAT volume serial number.  mformat makes one up from the *clock* (two
# runs in the same second match, a second apart do not), and it does not
# honour SOURCE_DATE_EPOCH for it, so it is given one: the same two fields DOS
# FORMAT itself used, month/day and hour/minute of the image's timestamp.
SERIAL = ((FIXED[1] << 8 | FIXED[2]) | ((FIXED[3] << 8 | FIXED[4]) << 16))


# --------------------------------------------------------------- helpers ----
def have(cmd):
    return shutil.which(cmd) is not None


def mtools_dir():
    d = os.environ.get("MTOOLS_DIR", os.path.expanduser("~/tools/sysroot/usr/bin"))
    return d if os.path.isdir(d) else ""


def mtool(cmd, *args):
    exe = os.path.join(mtools_dir(), cmd) if mtools_dir() else (shutil.which(cmd) or cmd)
    r = subprocess.run([exe, *args], capture_output=True, text=True,
                       stdin=subprocess.DEVNULL)
    if r.returncode != 0:
        raise SystemExit(f"mkmedia: {cmd} failed:\n{r.stdout}\n{r.stderr}")
    return r


def dos_text(path, content):
    """Write a DOS text file (CRLF, latin-1), as tests/dos_harness.py does."""
    content = content.replace("\r\n", "\n").replace("\r", "\n")
    with open(path, "wb") as f:
        f.write(content.replace("\n", "\r\n").encode("latin-1"))


def stage_files(stage):
    """(host path, name) for every file directly in the stage directory."""
    out = []
    for n in sorted(os.listdir(stage)):
        p = os.path.join(stage, n)
        if os.path.isfile(p):
            out.append((p, n))
    return out


def stage_docs(stage):
    d = os.path.join(stage, "docs")
    if not os.path.isdir(d):
        return []
    return [(os.path.join(d, n), n) for n in sorted(os.listdir(d))
            if os.path.isfile(os.path.join(d, n))]


# --------------------------------------------------------------- floppy -----
# The FDCONFIG.SYS a bootable DOS floppy gets: the shell out of the FreeDOS
# boot image, and the drivers this pack has, each one after its comment.  A
# driver whose device is not there says so and drops out (that is what the
# probe test measures), so a floppy with all of them on it boots on a machine
# that has none of the devices - which is the point of a driver disk.
DOS_CONFIG = """\
SET DOSDIR=A:\\FREEDOS
SHELL=A:\\FREEDOS\\BIN\\COMMAND.COM A:\\FREEDOS\\BIN /E:512 /P
FILES=30
BUFFERS=15
LASTDRIVE=Z
DEVICE=A:\\VBLK.SYS
DEVICE=A:\\VSCSI.SYS
DEVICE=A:\\VCDROM.SYS
DEVICE=A:\\VASPI.SYS
DEVICE=A:\\VRNG.SYS
DEVICE=A:\\VNET.SYS
DEVICE=A:\\V9PFAT.SYS
REM
REM VIRTCON.SYS is on this disk but is NOT loaded here.  With no
REM virtio-serial device in the machine its INIT does not return and the
REM boot stops at that line - measured, and written up in STATUS.md (the
REM driver's host->guest direction is still the open item).  Put the line
REM below back in when the machine really has a virtio-serial device:
REM
REM DEVICE=A:\\VIRTCON.SYS
"""

DOS_AUTOEXEC = """\
@echo off
SET PATH=A:\\;A:\\FREEDOS\\BIN
ECHO.
ECHO  virtio9x - virtio drivers for DOS            version {version}
ECHO.
ECHO   A:\\ holds the drivers and the tools.  This floppy boots them from
ECHO   FDCONFIG.SYS: edit that file to add or drop the ones you want.
ECHO   (VIRTCON.SYS is the one exception - it is there but not loaded,
ECHO   because without a virtio-serial device it stops the boot.)
ECHO.
ECHO   VPROBE.EXE  says which virtio devices are there
ECHO   VDIR.EXE C  lists a drive a driver gave you
ECHO   RNGTEST.EXE / PKTTEST.EXE / VGPUTEST.EXE / MOUSTEST.EXE exercise one
ECHO.
ECHO   The same files, with the documentation, are on the CD.
ECHO.
ECHO V9X-MEDIA-BOOT-OK > COM1
"""

WIN9X_README = """\
virtio9x - virtio drivers for Windows 95/98/Me      version {version}

This floppy carries the 9x side of the pack.  A 9x machine cannot boot from
it (98 has no boot-from-floppy path into Windows); its job is to get the
files into the guest - attach the floppy in the VM, or the CD, and copy.

  VSCON9X.VXD   virtio-console      VINPUT9X.VXD  virtio-input
  VGPU9X.VXD    virtio-gpu          V9P9X.VXD     virtio-9p (a host share)
  VRNG9X.VXD    virtio-rng
  VNET9X.SYS    virtio-net as an NDIS 4.0 miniport (+ VNET9X.INF)
  VSCSI9X.MPD   virtio-scsi as a SCSI miniport      (+ VSCSI9X.INF)
  VBLK9X.MPD    virtio-blk as a SCSI miniport       (+ VBLK9X.INF)

  OEMSETUP.INF   both storage miniports as a *setup* driver disk

To install 98 onto a virtio-scsi or virtio-blk disk, hand this disk to 98's
setup when it asks for a driver for the hard disk controller - setup reads
OEMSETUP.INF from it.  From Windows, the same two drivers install through Add
New Hardware / Device Manager with VSCSI9X.INF and VBLK9X.INF, or by the class
node under Services\\Class\\SCSIAdapter (see MANIFEST.TXT).

MANIFEST.TXT has the install lines for each, and README.MD has the status of
every driver.  The VxDs are static drivers: copy them to \\WINDOWS\\SYSTEM and
name them under
  HKEY_LOCAL_MACHINE\\System\\CurrentControlSet\\Services\\VxD\\<NAME>
Do NOT also add a [386Enh] device= line: 98 then loads a VxD twice.
"""


def build_floppy(out, side, stage, version, fd_boot=None, label=None):
    if not (have("mformat") or mtools_dir()):
        raise SystemExit("mkmedia: mtools not found (mformat); see tools/ci_deps.sh")
    files = stage_files(stage)
    if os.path.exists(out):
        os.unlink(out)

    # mtools works on files, not on memory: the boot sector, the kernel and
    # the shell are pulled *out* of the FreeDOS image (and the generated
    # CONFIG.SYS/AUTOEXEC.BAT written) here, and this is a real temporary
    # directory that goes away again - a fixed `.mkmedia` beside the output
    # left a directory in build/release/ every run.
    with tempfile.TemporaryDirectory(prefix="mkmedia-") as tmpdir:
        build_floppy_into(out, side, version, fd_boot, label, files, tmpdir)
    return out


def build_floppy_into(out, side, version, fd_boot, label, files, tmpdir):
    if side == "dos" and fd_boot:
        # the boot sector, kernel and shell come out of the FreeDOS boot image
        with open(fd_boot, "rb") as f:
            bootsect = f.read(SEC)
        bs = os.path.join(tmpdir, "bootsect.bin")
        with open(bs, "wb") as f:
            f.write(bootsect)
        mtool("mformat", "-C", "-f", "1440", "-N", "%08x" % SERIAL,
              "-B", bs, "-i", out, "::")
        mtool("mmd", "-i", out, "::/FREEDOS", "::/FREEDOS/BIN")
        k = os.path.join(tmpdir, "KERNEL.SYS")
        mtool("mcopy", "-i", fd_boot, "-o", "::/KERNEL.SYS", k)
        mtool("mcopy", "-i", out, "-o", k, "::/KERNEL.SYS")
        c = os.path.join(tmpdir, "COMMAND.COM")
        mtool("mcopy", "-i", fd_boot, "-o", "::/FREEDOS/BIN/COMMAND.COM", c)
        mtool("mcopy", "-i", out, "-o", c, "::/FREEDOS/BIN/COMMAND.COM")
        cfg = os.path.join(tmpdir, "FDCONFIG.SYS")
        dos_text(cfg, DOS_CONFIG)
        mtool("mcopy", "-i", out, "-o", cfg, "::/FDCONFIG.SYS")
        ae = os.path.join(tmpdir, "AUTOEXEC.BAT")
        dos_text(ae, DOS_AUTOEXEC.format(version=version))
        mtool("mcopy", "-i", out, "-o", ae, "::/AUTOEXEC.BAT")
    else:
        opts = ["-C", "-f", "1440", "-N", "%08x" % SERIAL, "-i", out]
        if label:
            opts += ["-v", label]
        opts += ["::"]
        mtool("mformat", *opts)
        readme = os.path.join(tmpdir, "README.TXT")
        dos_text(readme, WIN9X_README.format(version=version))
        mtool("mcopy", "-i", out, "-o", readme, "::/README.TXT")

    for host, name in files:
        # ISO/FAT both want a name; a stage name is already 8.3 for the drivers
        # and tools (the build writes those), and README.md/MANIFEST.txt are
        # 8.3 once uppercased - a name that is not gets a warning rather than
        # a silently mangled short name in the guest
        base, _, ext = name.partition(".")
        if len(base) > 8 or len(ext) > 3:
            print(f"mkmedia: warning: {name} is not an 8.3 name")
        mtool("mcopy", "-i", out, "-o", host, "::/" + name.upper())
    return out


# --------------------------------------------------------------- ISO9660 ----
def both32(v):
    return struct.pack("<I", v) + struct.pack(">I", v)


def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def dir_time():
    # 7 bytes: years since 1900, month, day, hour, min, sec, gmtoff
    return bytes([FIXED[0] - 1900, FIXED[1], FIXED[2],
                  FIXED[3], FIXED[4], FIXED[5], 0])


def vol_time():
    # 17 bytes: YYYYMMDDHHMMSSCC + a timezone byte (0 = UTC)
    return ("%04d%02d%02d%02d%02d%02d00" % FIXED).encode() + b"\x00"


class Ent:
    def __init__(self, ident, isdir, size=0):
        self.ident = ident              # bytes, as it goes in a directory record
        self.isdir = isdir
        self.size = size
        self.extent = 0
        self.children = []
        self.parent = None
        self.number = 0
        self.data = b""

    def record(self, extent=None, size=None, ident=None):
        ident = self.ident if ident is None else ident
        extent = self.extent if extent is None else extent
        size = self.size if size is None else size
        n = 33 + len(ident)
        if len(ident) % 2 == 0:
            n += 1
        r = bytearray(n)
        r[0] = n
        r[2:10] = both32(extent)
        r[10:18] = both32(size)
        r[18:25] = dir_time()
        r[25] = 2 if self.isdir else 0
        r[28:32] = both16(1)
        r[32] = len(ident)
        r[33:33 + len(ident)] = ident
        return bytes(r)


def iso_ident(name):
    """A level-2 identifier: A-Z 0-9 _ . - , up to 31 characters."""
    out = []
    for ch in name.upper():
        out.append(ch if (ch.isalnum() or ch in "_.-") else "_")
    s = "".join(out)
    s = s[:31].rstrip(".")
    return s or "_"


def build_iso(out, stage, version, volume_id, boot_floppy=None, media_type=2):
    root = Ent(b"\x00", True)
    nodes = [root]

    def add(parent, name, isdir, data=b""):
        ident = iso_ident(name)
        while ident in {c.ident for c in parent.children}:
            ident = (ident[:29] + "~1") if len(ident) > 29 else ident + "_"
        node = Ent(ident.encode("ascii"), isdir, len(data))
        node.parent = parent
        node.data = data
        parent.children.append(node)
        nodes.append(node)
        return node

    for host, name in stage_files(stage):
        with open(host, "rb") as f:
            add(root, name, False, data=f.read())
    docs = stage_docs(stage)
    if docs:
        d = add(root, "DOCS", True)
        for host, name in docs:
            with open(host, "rb") as f:
                add(d, name, False, data=f.read())

    # ISO9660 wants ";1" after a file name (a file *version*)
    for e in nodes:
        if not e.isdir:
            e.ident = e.ident + b";1"

    # directory numbers: breadth first, and alphabetical inside a level
    order = []
    level = [root]
    root.number = 1
    n = 1
    while level:
        nxt = []
        for d in sorted(level, key=lambda x: x.ident):
            order.append(d)
            for c in sorted(d.children, key=lambda x: x.ident):
                if c.isdir:
                    n += 1
                    c.number = n
                    nxt.append(c)
        level = nxt
    dirs = order                       # already in ascending number order

    # a directory's size: its own '.' and '..' plus one record per child,
    # rounded up to a block.  (This does not depend on any extent.)
    for d in dirs:
        n2 = len(d.record(ident=b"\x00")) + len(d.record(ident=b"\x01"))
        for c in d.children:
            n2 += len(c.record())
        d.size = ((n2 + BLK - 1) // BLK) * BLK

    # path tables
    def pt(le):
        pk = ("<" if le else ">")
        buf = bytearray()
        for d in dirs:
            ident = b"\x00" if d is root else d.ident
            buf += bytes([len(ident), 0])
            buf += struct.pack(pk + "I", d.extent)
            buf += struct.pack(pk + "H", d.parent.number if d.parent else 1)
            buf += ident
            if len(ident) % 2:
                buf += b"\x00"
        return bytes(buf)

    # layout: 16 PVD, [17 boot record], terminator, path tables, directories,
    # [boot catalog], [boot image], file data
    lba = 16
    pvd_lba = 16
    lba += 1
    brvd_lba = None
    if boot_floppy:
        brvd_lba = lba
        lba += 1
    term_lba = lba
    lba += 1

    pt_lba = lba
    pt_lba_m = pt_lba + ((len(pt(True)) + BLK - 1) // BLK)
    lba = pt_lba_m + ((len(pt(False)) + BLK - 1) // BLK)
    for d in dirs:
        d.extent = lba
        lba += d.size // BLK

    cat_lba = boot_lba = None
    if boot_floppy:
        cat_lba = lba
        lba += 1
        with open(boot_floppy, "rb") as f:
            bootimg = f.read()
        boot_lba = lba
        lba += (len(bootimg) + BLK - 1) // BLK
    else:
        bootimg = b""

    files = [e for e in nodes if not e.isdir]
    for e in files:
        e.extent = lba
        lba += max(1, (len(e.data) + BLK - 1) // BLK)
    total = lba

    img = bytearray(BLK * total)

    # --- primary volume descriptor
    pvd = bytearray(BLK)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[8:40] = b"VIRTIO9X".ljust(32)
    pvd[40:72] = volume_id.encode("ascii")[:32].ljust(32)
    pvd[80:88] = both32(total)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(BLK)
    pvd[132:140] = both32(len(pt(True)))
    pvd[140:144] = struct.pack("<I", pt_lba)
    pvd[148:152] = struct.pack(">I", pt_lba_m)
    pvd[156:190] = root.record()
    pvd[190:318] = ("virtio9x " + version).ljust(128).encode()[:128]
    pvd[318:446] = b"virtio9x".ljust(128)
    pvd[446:574] = b"virtio9x".ljust(128)
    pvd[574:702] = (f"virtio9x drivers for {volume_id}").encode()[:128].ljust(128)
    pvd[813:830] = vol_time()
    pvd[830:847] = vol_time()
    pvd[847:864] = b"0" * 16 + b"\x00"
    pvd[864:881] = b"0" * 16 + b"\x00"
    pvd[881] = 1
    img[pvd_lba * BLK:(pvd_lba + 1) * BLK] = pvd

    if boot_floppy:
        # The boot record volume descriptor.  ECMA-119 gives its fields as
        # BP1 type, BP2-6 "CD001", BP7 version, BP8-39 boot system identifier
        # (32 bytes), BP40-71 boot identifier (32), BP72+ boot system use - so
        # in 0-based offsets the identifier is 7..38 and the four-byte El
        # Torito boot catalog pointer sits at the start of the system-use
        # area, offset 71 (SeaBIOS reads `buf[0x47]`).  Getting either of
        # those wrong by one produces an image that is otherwise valid and
        # simply does not boot: the first version of this had the identifier
        # at 8 and the pointer at 72, and SeaBIOS ignored it.
        br = bytearray(BLK)
        br[1:6] = b"CD001"
        br[6] = 1
        br[7:39] = b"EL TORITO SPECIFICATION".ljust(32, b"\x00")
        br[71:75] = struct.pack("<I", cat_lba)
        assert len(br) == BLK
        img[brvd_lba * BLK:(brvd_lba + 1) * BLK] = br

    term = bytearray(BLK)
    term[0] = 0xFF
    term[1:6] = b"CD001"
    term[6] = 1
    img[term_lba * BLK:(term_lba + 1) * BLK] = term

    lpt = pt(True)
    img[pt_lba * BLK:pt_lba * BLK + len(lpt)] = lpt
    mpt = pt(False)
    img[pt_lba_m * BLK:pt_lba_m * BLK + len(mpt)] = mpt

    for d in dirs:
        # The first two records of a directory are '.' and '..', and their
        # identifiers are the single bytes 0x00 and 0x01 - *not* the
        # directory's own name and not each other's.  Both of the mistakes
        # this replaces were caught by reading the image back: naming the
        # entry '.' was read as a child of itself, and writing 0x00 for both
        # left a reader with two '.' entries and no parent (pycdlib says
        # "Failed adding duplicate name to parent").
        recs = [d.record(ident=b"\x00"),
                d.record(ident=b"\x01", extent=(d.parent or d).extent,
                         size=(d.parent or d).size)]
        for c in sorted(d.children, key=lambda x: x.ident):
            recs.append(c.record())
        data = b"".join(recs)
        img[d.extent * BLK:d.extent * BLK + len(data)] = data

    if boot_floppy:
        cat = bytearray(BLK)
        val = bytearray(32)
        val[0] = 0x01                       # validation entry
        val[1] = 0x00                       # platform: x86
        # the id string is 24 bytes at offset 4; the slice must be the *same*
        # length as what is assigned to it, or the bytearray is resized (and
        # the next line then writes past the end)
        val[4:28] = b"virtio9x boot catalog".ljust(24, b"\x00")
        assert len(val) == 32
        val[30], val[31] = 0x55, 0xAA
        s = sum(struct.unpack("<16H", bytes(val))) & 0xFFFF
        val[28:30] = struct.pack("<H", (0x10000 - s) & 0xFFFF)
        de = bytearray(32)
        de[0] = 0x88                       # bootable
        de[1] = media_type                 # 2 = 1.44 MB floppy emulation
        de[2:4] = struct.pack("<H", 0)     # load segment 0 (BIOS default)
        # one 512-byte sector is what a floppy emulation entry loads - the
        # boot sector; the rest is served by the BIOS from this same image
        # (genisoimage writes 1 for a floppy boot image too)
        de[6:8] = struct.pack("<H", 1)
        # the load RBA is the image's *CD block* number, not a 512-byte unit
        # count: genisoimage writes `get_733(de->isorec.extent)` there and
        # SeaBIOS reads it as a CD sector (`dop.lba = lba`, and the emulation
        # adds `op->lba / 4`).  Writing `block * 4` - which is what the first
        # version of this did - makes the BIOS load the image from four times
        # too far into the disc and jump into whatever is there.
        de[8:12] = struct.pack("<I", boot_lba)
        cat[0:32] = val
        cat[32:64] = de
        img[cat_lba * BLK:(cat_lba + 1) * BLK] = cat
        img[boot_lba * BLK:boot_lba * BLK + len(bootimg)] = bootimg

    for e in files:
        img[e.extent * BLK:e.extent * BLK + len(e.data)] = e.data

    # The whole image is one preallocated bytearray and every write into it is
    # a slice assignment; a slice whose value is a different length *resizes*
    # it (that is not an error in Python), which shifts everything after the
    # write and produces an image that is subtly wrong everywhere - a reader
    # then reports an unrelated fault, or the CD simply does not boot.  Two
    # such writes are what the first version of this function had, so the
    # length is checked here rather than trusted.
    assert len(img) == BLK * total, (len(img), BLK * total)
    with open(out, "wb") as f:
        f.write(bytes(img))
    return out


# ------------------------------------------------------------------ main ----
def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("kind", choices=("floppy", "iso"))
    ap.add_argument("--side", required=True, choices=("dos", "win9x"))
    ap.add_argument("--stage", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("--fd-boot", default=os.environ.get(
        "FD_BOOT", os.path.expanduser("~/dl/fd/144m/x86BOOT.img")))
    ap.add_argument("--boot-floppy", default=None,
                    help="ISO: an El Torito boot image (the floppy)")
    a = ap.parse_args()

    if not os.path.isdir(a.stage):
        raise SystemExit(f"mkmedia: no stage directory {a.stage}")

    if a.kind == "floppy":
        label = "VIRTIO9XDOS" if a.side == "dos" else "VIRTIO9X9X"
        build_floppy(a.out, a.side, a.stage, a.version,
                     fd_boot=(a.fd_boot if a.side == "dos" else None),
                     label=label)
        print(f"  {a.out} ({os.path.getsize(a.out)} bytes, 1.44 MB floppy)")
    else:
        vol = "VIRTIO9X_DOS" if a.side == "dos" else "VIRTIO9X_9X"
        build_iso(a.out, a.stage, a.version, vol,
                  boot_floppy=a.boot_floppy,
                  media_type=2)
        print(f"  {a.out} ({os.path.getsize(a.out)} bytes, ISO-9660"
              + (", El Torito boot" if a.boot_floppy else "") + ")")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
