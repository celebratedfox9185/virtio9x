#!/usr/bin/env python3
"""win9x_install.py - build a Windows 9x test VM and start an unattended install.

    tests/win9x_install.py --start          # prepare and boot the installer
    tests/win9x_install.py --shot out.png   # screendump of the running VM
    tests/win9x_install.py --key ret        # send a key to the running VM
    tests/win9x_install.py --stop

The disk is partitioned and formatted on the host (mtools), so the installer
only has to copy files: no FDISK/FORMAT interaction.  Setup runs from the CD
with a batch INF, which takes care of the product key and the questions that
can be answered up front.
"""
import argparse
import os
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD = os.path.join(ROOT, "build")
MTOOLS = os.path.expanduser("~/tools/sysroot/usr/bin")
MTOOLS = MTOOLS if os.path.isdir(MTOOLS) else "/usr/bin"

ISO_ME = os.path.expanduser("~/dl/winme.iso")
ISO_98 = os.path.expanduser("~/dl/win98se.iso")
BOOTIMG = os.path.expanduser("~/dl/win98boot.img")

DISK = os.path.join(BUILD, "win9x.img")
FLOPPY = os.path.join(BUILD, "win9x-boot.img")
QMP = "/tmp/win9x-qmp.sock"
MON = "/tmp/win9x-mon.sock"
DISK_MB = 700
PART_LBA = 63

DEFAULT_KEY = "K4HVD-Q9TJ9-6CRX9-C9G68-RQ2D3"   # Win98 SE retail
KEY = os.environ.get("WIN9X_KEY", DEFAULT_KEY)
ISO = os.environ.get("WIN9X_ISO", ISO_98)

# The installed base image is kept between runs on the machine that runs the 9x
# tests (images/, gitignored - it is a copy of Windows, so it is not
# distributed).  An unattended 98 SE install takes the better part of an hour
# under TCG (and needs the ISO plus a product key), while the image is 700 MB of
# mostly-free FAT and compresses to a fraction of that.  So the rig does not
# install a machine twice: a fresh one is unpacked
# from this file, and everything a test does afterwards is expected to be
# undone by simply putting the base image back (tests/win9x_deploy.py never
# writes to it - it always works on build/win9x.img).
BASEIMG = os.path.join(ROOT, "images", "win98se-base.img.xz")


def mtool(cmd, *args, check=True):
    exe = os.path.join(MTOOLS, cmd)
    # stdin must not be inherited: mtools asks questions on it (mmd on a
    # directory that already exists is one) and the rig then waits for input
    # that never comes - a hang that looks like a stuck VM
    r = subprocess.run([exe, *args], capture_output=True, text=True,
                       stdin=subprocess.DEVNULL, timeout=120)
    if check and r.returncode != 0:
        sys.stderr.write(f"{cmd}: {r.stdout}\n{r.stderr}\n")
        raise SystemExit(1)
    return r


def write_mbr_code(disk):
    """A partition table without boot code is not a bootable disk (FDISK would
    have written the loader): assemble tools/mbr.asm and drop it in."""
    src = os.path.join(ROOT, "tools", "mbr.asm")
    out = os.path.join(BUILD, "mbr.bin")
    subprocess.run(["nasm", "-f", "bin", "-o", out, src], check=True)
    code = open(out, "rb").read()
    with open(disk, "r+b") as f:
        f.seek(0)
        f.write(code[:446])


def restore_base(force=True):
    """Unpack the installed base image into build/win9x.img.

    With force (the default, and what --restore-base asks for) an existing
    build/win9x.img is thrown away: "restore" is the operation a test wants
    after it has broken something, and a silent no-op because the file exists
    is exactly the wrong behaviour (that cost a boot: a damaged disk was
    "restored" and then refused every mtools write).  --start/--resume only
    unpack when the disk is missing.
    """
    if os.path.exists(DISK) and not force:
        return DISK
    if not os.path.exists(BASEIMG):
        return None
    print(f"[win9x] unpacking {BASEIMG} -> {DISK}")
    with open(DISK, "wb") as out:
        subprocess.run(["xz", "-dc", BASEIMG], stdout=out, check=True)
    return DISK


def snapshot_base():
    """Compress the installed disk into images/win98se-base.img.xz.

    That file is what --restore-base unpacks and what every test works on a
    copy of; it is gitignored (a Windows install is not something to publish)
    and tools/check_pitfalls.py refuses a commit that tracks it.
    """
    os.makedirs(os.path.dirname(BASEIMG), exist_ok=True)
    tmp = BASEIMG + ".new"
    with open(tmp, "wb") as out:
        subprocess.run(["xz", "-T0", "-6", "-c", DISK], stdout=out, check=True)
    os.replace(tmp, BASEIMG)
    print(f"[win9x] snapshot: {BASEIMG} "
          f"({os.path.getsize(BASEIMG)} bytes)")
    return BASEIMG


def build_disk():
    """MBR with one active FAT16 partition, formatted on the host."""
    if os.path.exists(DISK):
        return DISK
    restore_base()
    if os.path.exists(DISK):
        return DISK
    size = DISK_MB * 1024 * 1024
    with open(DISK, "wb") as f:
        f.truncate(size)
    with open(DISK, "r+b") as f:
        f.seek(0x1BE)
        start = PART_LBA
        count = size // 512 - PART_LBA
        # bootable, CHS start 0/1/1, type 0x06 (FAT16), CHS end 1023/15/63
        # (15 heads: the geometry is the one the BIOS reports, see the BPB note
        # below - 98's boot sector loads itself with CHS computed from the BPB,
        # so a BPB that disagrees with the BIOS ends in "Disk I/O error")
        f.write(bytes([0x80, 0x01, 0x01, 0x00, 0x06, 0x0F, 0xFF, 0xFF]) +
                struct.pack("<II", start, count))
        f.seek(510)
        f.write(b"\x55\xaa")
    write_mbr_code(DISK)
    # 16 heads x 63 sectors: that is the geometry QEMU's BIOS reports for a
    # disk this size, and Win98's boot sector reads the BPB to work out where
    # IO.SYS is - with 255 heads it computes the wrong CHS and the machine
    # stops at "Disk I/O error / Replace the disk, and then press any key".
    # (The FAT itself does not depend on the geometry, so a disk formatted with
    # different values can be repaired in place by fixing these two BPB words.)
    mtool("mformat", "-i", f"{DISK}@@{PART_LBA*512}",
          "-T", str(size // 512 - PART_LBA), "-h", "16", "-s", "63", "::")
    return DISK


def build_floppy():
    """Boot disk with himem + the CD-ROM driver, running setup unattended."""
    if os.path.exists(FLOPPY):
        os.unlink(FLOPPY)
    subprocess.run(["cp", BOOTIMG, FLOPPY], check=True)
    cfg = ("device=himem.sys /testmem:off\n"
           "device=oakcdrom.sys /D:oemcd001\n"
           "files=40\nbuffers=20\nlastdrive=z\n")
    autoexec = ("@echo off\n"
                "SET PATH=A:\\\n"
                "LH MSCDEX.EXE /D:oemcd001 /L:D\n"
                "echo V9X: starting setup\n"
                "D:\\SETUP.EXE /ie /im /is /iq /id /noreboot A:\\MSBATCH.INF\n"
                "echo V9X: setup returned\n")
    for name, text in (("CONFIG.SYS", cfg), ("AUTOEXEC.BAT", autoexec),
                       ("MSBATCH.INF", msbatch())):
        path = os.path.join(BUILD, "tmp-" + name.lower())
        with open(path, "wb") as f:
            f.write(text.replace("\n", "\r\n").encode("latin-1"))
        mtool("mcopy", "-i", FLOPPY, "-o", path, "::" + name)
    return FLOPPY


def msbatch():
    return ("[BatchSetup]\n"
            "Version=3.0\n"
            "SaveDate=12/21/2026\n"
            "\n"
            "[Version]\n"
            'Signature="$CHICAGO$"\n'
            "\n"
            "[Setup]\n"
            "Express=1\n"
            "InstallDir=C:\\WINDOWS\n"
            "InstallType=1\n"
            f"ProductKey={KEY}\n"
            "EBDBoot=1\n"
            "ShowSubSys=0\n"
            "\n"
            "[NameAndOrg]\n"
            "Name=virtio9x\n"
            "Org=\n"
            "\n"
            # without these, the GUI phase stops at "You must provide computer
            # and workgroup names" and waits for a click (it did exactly that
            # on the first run of this rig)
            "[Network]\n"
            "ComputerName=VIRTIO9X\n"
            "Workgroup=WORKGROUP\n"
            "Description=virtio9x test machine\n")


def qmp(cmd):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(QMP)
    f = s.makefile("rwb", buffering=0)
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()
    f.write((cmd + "\n").encode())
    r = f.readline()
    s.close()
    return r.decode(errors="replace").strip()


def start(args):
    build_disk()
    build_floppy()
    for p in (QMP, MON):
        if os.path.exists(p):
            os.unlink(p)
    iso = ISO
    cmd = ["qemu-system-i386", "-M", "pc", "-m", "128", "-cpu", "pentium",
           "-display", "none",
           "-serial", "file:" + os.path.join(BUILD, "win9x-serial.log"),
           "-qmp", "unix:" + QMP + ",server,nowait",
           "-monitor", "unix:" + MON + ",server,nowait",
           "-drive", f"file={DISK},format=raw,if=ide,index=0,media=disk",
           "-cdrom", iso,
           "-boot", "c" if args.resume else "a"]
    if not args.resume:
        cmd[cmd.index("-cdrom"):cmd.index("-cdrom")] = ["-fda", FLOPPY]
    log = open(os.path.join(BUILD, "win9x-qemu.log"), "w")
    p = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT,
                         start_new_session=True)
    with open(os.path.join(BUILD, "win9x.pid"), "w") as f:
        f.write(str(p.pid))
    print(f"[win9x] started pid {p.pid}, disk {DISK}, iso {iso}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--start", action="store_true")
    ap.add_argument("--resume", action="store_true",
                    help="boot the installed disk (setup's GUI phase) instead of the installer floppy")
    ap.add_argument("--snapshot", action="store_true",
                    help="compress build/win9x.img into images/"
                         "win98se-base.img.xz, what --restore-base unpacks "
                         "(do this with the VM stopped, before any test "
                         "touches the install)")
    ap.add_argument("--restore-base", action="store_true",
                    help="unpack the base image into build/win9x.img")
    ap.add_argument("--stop", action="store_true")
    ap.add_argument("--shot")
    ap.add_argument("--key")
    ap.add_argument("--drive", action="store_true",
                    help="send the keys setup waits for (EULA: tab, space, alt-n)")
    args = ap.parse_args()
    os.makedirs(BUILD, exist_ok=True)
    if args.snapshot:
        snapshot_base()
        return 0
    if args.restore_base:
        return 0 if restore_base(force=True) else 1
    if args.start or args.resume:
        return start(args)
    if args.stop:
        try:
            qmp('{"execute":"quit"}')
        except Exception as e:
            print("quit failed:", e)
        # only the VM this script started: killing every qemu would take the
        # DOS test rig (or a second install) down with it
        pidfile = os.path.join(BUILD, "win9x.pid")
        if os.path.exists(pidfile):
            pid = int(open(pidfile).read().strip() or 0)
            if pid:
                try:
                    os.kill(pid, 15)
                except OSError:
                    pass
            os.unlink(pidfile)
        return 0
    if args.shot:
        print(qmp('{"execute":"screendump","arguments":{"filename":"%s"}}'
                  % os.path.abspath(args.shot)))
        return 0
    if args.drive:
        # QMP wants the modifier and the key as separate events
        for keys in (["tab"], ["spc"], ["alt", "n"]):
            payload = ",".join('{"type":"qcode","data":"%s"}' % k for k in keys)
            print(qmp('{"execute":"send-key","arguments":{"keys":[%s]}}' % payload))
            time.sleep(1.5)
        return 0
    if args.key:
        print(qmp('{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"%s"}]}}'
                  % args.key))
        return 0
    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
