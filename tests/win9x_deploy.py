#!/usr/bin/env python3
"""win9x_deploy.py - put a 9x driver into the installed test VM, headless.

The VM is the one tests/win9x_install.py built (build/win9x.img).  Its disk is
a plain FAT16 partition, so files go in and out with mtools while the VM is
stopped, and what the drivers say comes back on COM1 - the same trick the DOS
rig uses (tests/dos_harness.py).

    tests/win9x_deploy.py --stop
    tests/win9x_deploy.py --install build/vscsi9x.mpd     # file + registry + startup
    tests/win9x_deploy.py --start --virtio-scsi build/scsi0.img
    tests/win9x_deploy.py --serial --wait 120

How a 9x storage driver is registered (the two values, from Microsoft's own
9x INFs - the Adaptec and M-Systems ones on the CD - and from RDC's IDENT,
which is the 9x miniport this pack is modelled on):

    HKLM\\System\\CurrentControlSet\\Services\\Class\\SCSI\\<n>
        DevLoader  = *IOS
        PortDriver = VSCSI9X.MPD

and the .MPD lives in WINDIR\\SYSTEM\\IOSUBSYS (DirID 12), next to
SCSIPORT.PDR.  IOS loads the port driver named by PortDriver and calls its
exported DriverEntry.

The registry is written from inside the guest: a .REG file is dropped on the
disk and a .BAT in the Startup folder runs `REGEDIT /S V9XDEP.REG` at the next
boot.  That avoids driving Device Manager over QMP, and the driver logs to COM1
so the result is readable without a display.
"""
import argparse
import os
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import win9x_install as wi                     # noqa: E402  (same rig, one place)
import dos_harness as dh                       # noqa: E402  (its disk builder)

BUILD = wi.BUILD
DISK = wi.DISK
QMP = wi.QMP
SERIAL = os.path.join(BUILD, "win9x-serial.log")

IOSDIR = "WINDOWS/SYSTEM/IOSUBSYS"
STARTUP = "WINDOWS/Start Menu/Programs/StartUp"
INSTANCE = "0000"
CLASS = "SCSI"

MFILE = f"{DISK}@@{wi.PART_LBA * 512}"


def qmp(cmd):
    return wi.qmp(cmd)


def mtool(cmd, *args, check=True):
    return wi.mtool(cmd, *args, check=check)


def mmd(path):
    mtool("mmd", "-i", MFILE, "::" + path, check=False)


def copy_to(local, dest):
    """local -> ::/dest on the 9x disk, creating the directories on the way."""
    parts = os.path.dirname(dest).replace("\\", "/").split("/")
    for i in range(1, len(parts) + 1):
        if parts[i - 1]:
            mmd("/".join(parts[:i]))
    mtool("mcopy", "-i", MFILE, "-o", local, "::" + dest)


def make_scsi_disk(path, mb=16):
    """A test disk for the virtio-scsi controller: an MBR with one FAT16
    partition and one file, so 9x has something to show when the miniport
    works (and nothing at all when it does not)."""
    hello = os.path.join(BUILD, "SCSIHELLO.TXT")
    with open(hello, "w") as f:
        f.write("virtio9x: this file is on a virtio-scsi disk\r\n")
    dh.make_disk_image(path, mb * 1024 * 1024 // 512,
                       copies=[(hello, "HELLO.TXT")])
    # its partition is the test payload, not a boot volume: clear the active
    # flag so SeaBIOS does not try to boot it ahead of the installed C:
    with open(path, "r+b") as f:
        f.seek(0x1BE)
        f.write(b"\x00")
    print("[win9x_deploy] built %s (%d MB, MBR + Fat16 + HELLO.TXT)"
          % (path, mb))
    return path


GEOM = (16, 63)          # what QEMU's BIOS reports for this disk


def geometry(fix=False):
    """Check (or repair) the volume's BPB geometry.

    Win98's boot sector works out where IO.SYS is from the BPB's heads and
    sectors-per-track.  QEMU's BIOS reports 16 heads x 63 sectors, so a volume
    formatted with anything else (mtools' -h 255 used to be used here) sends
    the boot sector to the wrong sectors and the machine stops at
    "Disk I/O error / Replace the disk, and then press any key" - before any
    driver or setup ever runs.  The FAT does not depend on the geometry, so
    the two words can simply be corrected.
    """
    import struct
    with open(DISK, "r+b") as f:
        f.seek(wi.PART_LBA * 512 + 0x18)
        spt = struct.unpack("<H", f.read(2))[0]
        heads = struct.unpack("<H", f.read(2))[0]
        print("[win9x_deploy] BPB: %d heads x %d sectors/track (BIOS: %d x %d)"
              % (heads, spt, GEOM[0], GEOM[1]))
        if (heads, spt) == GEOM:
            return 0
        if not fix:
            print("[win9x_deploy] mismatch: the guest will not boot from this "
                  "disk (pass --fix-geometry to correct it)")
            return 1
        f.seek(wi.PART_LBA * 512 + 0x18)
        f.write(struct.pack("<HH", GEOM[1], GEOM[0]))
        f.seek(0x1BE + 5)
        f.write(bytes([GEOM[0] - 1, 0xFF, 0xFF]))
        print("[win9x_deploy] corrected the BPB and the partition table")
    return 0


def vmid():
    pf = os.path.join(BUILD, "win9x.pid")
    if not os.path.exists(pf):
        return 0
    return int(open(pf).read().strip() or 0)


def send_keys(keys):
    payload = ",".join('{"type":"qcode","data":"%s"}' % k for k in keys)
    return qmp('{"execute":"send-key","arguments":{"keys":[%s]}}' % payload)


def stop(args):
    """Get the guest out of the way before touching its disk.

    A hard kill of a running 9x risks the FAT (it caches writes), so first the
    guest's own Shut Down is driven from the keyboard - Ctrl+Esc, u, Enter,
    Enter is the Start menu's Shut Down... in an English 98 SE - and only if
    it does not go away is the power button (ACPI) and then the process used.
    """
    pid = vmid()
    if args.shutdown_keys and pid and os.path.exists("/proc/%d" % pid):
        try:
            send_keys(["esc"])          # the "Welcome to Windows 98" window
            time.sleep(2)
            send_keys(["ctrl", "esc"])
            time.sleep(2)
            send_keys(["u"])
            time.sleep(2)
            send_keys(["ret"])
            time.sleep(3)
            send_keys(["ret"])
        except Exception as e:
            print("[win9x_deploy] shutdown keys:", e)
        for _ in range(min(args.wait, 45)):
            time.sleep(1)
            if not os.path.exists("/proc/%d" % pid):
                print("[win9x_deploy] the guest shut down after %ds" % _)
                if os.path.exists(os.path.join(BUILD, "win9x.pid")):
                    os.unlink(os.path.join(BUILD, "win9x.pid"))
                return 0
    try:
        qmp('{"execute":"system_powerdown"}')
    except Exception as e:
        print("powerdown:", e)
    for _ in range(args.wait):
        time.sleep(1)
        if pid and not os.path.exists("/proc/%d" % pid):
            print("[win9x_deploy] the VM shut down after %ds" % _)
            if os.path.exists(os.path.join(BUILD, "win9x.pid")):
                os.unlink(os.path.join(BUILD, "win9x.pid"))
            return 0
    print("[win9x_deploy] still running, hard stop")
    try:
        qmp('{"execute":"quit"}')
    except Exception:
        pass
    if pid:
        try:
            os.kill(pid, 15)
        except OSError:
            pass
    for _ in range(20):
        time.sleep(0.5)
        if not pid or not os.path.exists("/proc/%d" % pid):
            break
    if pid and os.path.exists("/proc/%d" % pid):
        os.kill(pid, 9)
    if os.path.exists(os.path.join(BUILD, "win9x.pid")):
        os.unlink(os.path.join(BUILD, "win9x.pid"))
    return 0


def regfile(path, mpd, instance, cls=CLASS):
    text = (
        "REGEDIT4\r\n"
        "\r\n"
        "[HKEY_LOCAL_MACHINE\\System\\CurrentControlSet\\Services\\Class"
        f"\\{cls}\\{instance}]\r\n"
        '"DevLoader"="*IOS"\r\n'
        f'"PortDriver"="{mpd}"\r\n'
        '"DriverDesc"="virtio9x storage miniport"\r\n'
        '"Mfg"="virtio9x"\r\n'
        '"DontLoadIfConflict"="Y"\r\n')
    open(path, "w", newline="").write(text)
    return text


def install(args):
    mpd = os.path.basename(args.install).upper()
    copy_to(args.install, f"{IOSDIR}/{mpd}")
    reg = os.path.join(BUILD, "V9XDEP.REG")
    regfile(reg, mpd, args.instance)
    copy_to(reg, "V9XDEP.REG")
    bat = os.path.join(BUILD, "V9XDEP.BAT")
    open(bat, "w", newline="").write(
        "@echo off\r\n"
        "echo V9X: deploy start > COM1\r\n"
        f"copy /y C:\\V9XDEP.REG C:\\V9XDEP.OK > COM1\r\n"
        "REGEDIT /S C:\\V9XDEP.REG\r\n"
        "if exist C:\\V9XDEP.OK echo V9X: registry imported > COM1\r\n"
        f"echo V9X: {mpd} in {IOSDIR} > COM1\r\n")
    copy_to(bat, f"{STARTUP}/V9XDEP.BAT")
    print("[win9x_deploy] %s -> ::/%s/%s, registry import queued for the next "
          "boot (StartUp\\V9XDEP.BAT)" % (args.install, IOSDIR, mpd))
    return 0


def start(args):
    cmd = ["qemu-system-i386", "-M", "pc", "-m", "128", "-cpu", "pentium",
           "-display", "none",
           "-serial", "file:" + SERIAL,
           "-qmp", "unix:" + QMP + ",server,nowait",
           "-monitor", "unix:" + wi.MON + ",server,nowait",
           "-drive", f"file={DISK},format=raw,if=ide,index=0,media=disk"]
    for i, path in enumerate(args.virtio_scsi or []):
        if not os.path.exists(path):
            make_scsi_disk(path)
        cmd += ["-device", "virtio-scsi-pci,id=vs%02d" % i,
                "-drive", "id=vd%02d,file=%s,format=raw,if=none" % (i, path),
                "-device", "scsi-hd,drive=vd%02d" % i]
    for extra in args.extra or []:
        cmd += extra.split()
    cmd += ["-boot", "c"]
    for p in (QMP, wi.MON):
        if os.path.exists(p):
            os.unlink(p)
    log = open(os.path.join(BUILD, "win9x-qemu.log"), "a")
    p = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT,
                         start_new_session=True)
    open(os.path.join(BUILD, "win9x.pid"), "w").write(str(p.pid))
    print("[win9x_deploy] started pid %d" % p.pid)
    print("               " + " ".join(cmd))
    return 0


def serial(args):
    """Follow the COM1 log; the drivers write their lines here."""
    print("[win9x_deploy] watching %s for %ds" % (SERIAL, args.wait))
    pos = 0
    if args.from_start and os.path.exists(SERIAL):
        pos = 0
    elif os.path.exists(SERIAL):
        pos = os.path.getsize(SERIAL)
    end = time.time() + args.wait
    while time.time() < end:
        if os.path.exists(SERIAL):
            with open(SERIAL, "rb") as f:
                f.seek(pos)
                data = f.read()
                pos = f.tell()
            if data:
                sys.stdout.write(data.decode("latin1"))
                sys.stdout.flush()
        time.sleep(1)
    return 0


def scan(args):
    """What is in the 9x registry about the virtio function, if the hive is
    readable: prints the strings around the hardware id, which is how the
    device node and its instance number can be found without a display."""
    sysdat = "::/WINDOWS/SYSTEM.DAT"
    out = os.path.join(BUILD, "system.dat")
    mtool("mcopy", "-i", MFILE, "-o", sysdat, out, check=False)
    if not os.path.exists(out):
        print("[win9x_deploy] no WINDOWS/SYSTEM.DAT on the disk yet")
        return 1
    data = open(out, "rb").read()
    hits = 0
    for needle in (b"VEN_1AF4", b"1AF4", b"SCSI\\0"):
        i = data.find(needle)
        while i >= 0 and hits < 12:
            ctx = data[max(0, i - 60):i + 80]
            txt = "".join(c if 32 <= c < 127 else "." for c in ctx)
            print("  %-9s %s" % (needle.decode(), txt))
            hits += 1
            i = data.find(needle, i + 1)
    if not hits:
        print("[win9x_deploy] no virtio id in the hive (device not enumerated "
              "while a driver was absent?)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--stop", action="store_true")
    ap.add_argument("--shutdown-keys", action="store_true",
                    help="with --stop: drive the guest's Shut Down from the "
                         "keyboard (Ctrl+Esc, u, Enter, Enter) before falling "
                         "back to the power button - a running 9x caches "
                         "writes, so a hard kill risks its FAT")
    ap.add_argument("--install", metavar="MPD",
                    help="copy a .MPD to IOSUBSYS and queue the registry import")
    ap.add_argument("--instance", default=INSTANCE,
                    help="the Services\\Class\\SCSI instance number (default 0000)")
    ap.add_argument("--start", action="store_true")
    ap.add_argument("--virtio-scsi", action="append", metavar="IMG",
                    help="attach a virtio-scsi controller and this disk (a "
                         "missing image is built: MBR + FAT16 + HELLO.TXT)")
    ap.add_argument("--make-disk", metavar="IMG",
                    help="just build that test disk")
    ap.add_argument("--geometry", action="store_true",
                    help="check the installed volume's BPB geometry "
                         "(16x63, what QEMU's BIOS reports)")
    ap.add_argument("--fix-geometry", action="store_true",
                    help="with --geometry: correct it in place (the FAT does "
                         "not depend on the geometry, but 98's boot sector "
                         "stops at 'Disk I/O error' when it disagrees)")
    ap.add_argument("--extra", action="append", metavar="ARGS",
                    help="extra qemu arguments")
    ap.add_argument("--serial", action="store_true",
                    help="follow the COM1 log")
    ap.add_argument("--from-start", action="store_true",
                    help="with --serial: show the log from its beginning")
    ap.add_argument("--scan", action="store_true",
                    help="look for the virtio function in the guest registry")
    ap.add_argument("--inject", action="append", metavar="LOCAL:DEST")
    ap.add_argument("--ls", metavar="PATH", help="list a directory on the disk")
    ap.add_argument("--shot", metavar="PNG")
    ap.add_argument("--wait", type=int, default=60,
                    help="seconds (powerdown / serial follow)")
    args = ap.parse_args()
    os.makedirs(BUILD, exist_ok=True)

    if args.make_disk:
        make_scsi_disk(args.make_disk)
        return 0
    if args.geometry or args.fix_geometry:
        return geometry(fix=args.fix_geometry)
    if args.stop:
        return stop(args)
    if args.install:
        return install(args)
    if args.start:
        return start(args)
    if args.serial:
        return serial(args)
    if args.scan:
        return scan(args)
    if args.shot:
        print(qmp('{"execute":"screendump","arguments":{"filename":"%s"}}'
                  % os.path.abspath(args.shot)))
        return 0
    if args.ls:
        r = mtool("mdir", "-i", MFILE, "::/" + args.ls.strip("/"), check=False)
        print(r.stdout + r.stderr)
        return 0
    if args.inject:
        for spec in args.inject:
            local, _, dest = spec.partition(":")
            copy_to(local, dest)
            print("[win9x_deploy] %s -> ::/%s" % (local, dest))
        return 0
    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
