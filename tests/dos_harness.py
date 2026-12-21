#!/usr/bin/env python3
"""
dos_harness.py - build a FreeDOS test floppy and run it headless under QEMU.

    tests/dos_harness.py --help

The floppy is built from the FreeDOS 1.3 Floppy Edition boot disk (which
supplies the boot sector, KERNEL.SYS and COMMAND.COM - all freely
redistributable), plus whatever binaries and CONFIG/AUTOEXEC files you ask
for.  QEMU then boots it with the virtio devices under test attached, and
everything the guest writes to COM1 (115200 8N1) ends up in a log file, so a
test run needs no display and no keyboard.

Available QEMU roles for the virtio devices:

    blk[=path]     virtio-blk-pci   (default path: build/blk0.img)
    scsi[=path]    virtio-scsi-pci + one scsi-hd 0:0:0
    rng            virtio-rng-pci

Example:
    tests/dos_harness.py --role blk --role scsi --role rng \\
        --file build/vprobe.exe --run vprobe.exe --timeout 120
"""
import argparse
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD = os.path.join(ROOT, "build")
FD_BOOT = os.path.expanduser("~/dl/fd/144m/x86BOOT.img")
FD_BOOT_DIR = "/FREEDOS/BIN"
MTOOLS = os.path.expanduser("~/tools/sysroot/usr/bin")
MTOOLS = MTOOLS if os.path.isdir(MTOOLS) else "/usr/bin"

QEMU = os.environ.get("QEMU", "qemu-system-i386")


def mtool(cmd, *args, check=True):
    exe = os.path.join(MTOOLS, cmd)
    if not os.path.exists(exe):
        exe = shutil.which(cmd)
    r = subprocess.run([exe, *args], capture_output=True, text=True, timeout=120,
                       stdin=subprocess.DEVNULL)
    if check and r.returncode != 0:
        sys.stderr.write(f"{cmd} failed: {r.stdout}\n{r.stderr}\n")
        raise SystemExit(1)
    return r


def build_floppy(out, files, config=None, autoexec=None, from_fd=None):
    """files: list of (host_path, dos_name).  from_fd: extra files to pull
    out of the FreeDOS boot image (DOS paths)."""
    bootsect = os.path.join(BUILD, "bootsect.bin")
    with open(FD_BOOT, "rb") as f:
        data = f.read(512)
    with open(bootsect, "wb") as f:
        f.write(data)

    if os.path.exists(out):
        os.unlink(out)
    mtool("mformat", "-C", "-f", "1440", "-B", bootsect, "-i", out, "::")
    mtool("mmd", "-i", out, "::/FREEDOS")
    mtool("mmd", "-i", out, "::/FREEDOS/BIN")

    # kernel and shell out of the FreeDOS boot floppy
    tmp = os.path.join(BUILD, "tmp-kernel.sys")
    mtool("mcopy", "-i", FD_BOOT, "-o", "::/KERNEL.SYS", tmp)
    mtool("mcopy", "-i", out, "-o", tmp, "::/KERNEL.SYS")
    tmp2 = os.path.join(BUILD, "tmp-command.com")
    mtool("mcopy", "-i", FD_BOOT, "-o", f"::{FD_BOOT_DIR}/COMMAND.COM", tmp2)
    mtool("mcopy", "-i", out, "-o", tmp2, "::/FREEDOS/BIN/COMMAND.COM")

    if from_fd:
        for p in from_fd:
            name = os.path.basename(p)
            tmp3 = os.path.join(BUILD, "tmp-" + name)
            mtool("mcopy", "-i", FD_BOOT, "-o", f"::{p}", tmp3)
            mtool("mcopy", "-i", out, "-o", tmp3, f"::/{name}")

    if config is not None:
        cfgpath = os.path.join(BUILD, "tmp-config.sys")
        with open(cfgpath, "w", newline="\r\n") as f:
            f.write(config)
        mtool("mcopy", "-i", out, "-o", cfgpath, "::/FDCONFIG.SYS")
    if autoexec is not None:
        apath = os.path.join(BUILD, "tmp-autoexec.bat")
        with open(apath, "w", newline="\r\n") as f:
            f.write(autoexec)
        mtool("mcopy", "-i", out, "-o", apath, "::/AUTOEXEC.BAT")

    for host, dosname in files:
        mtool("mcopy", "-i", out, "-o", host, "::/" + dosname)
    return out


def make_fat_image(path, sectors, force=True):
    if force and os.path.exists(path):
        os.unlink(path)
    if not os.path.exists(path):
        mtool("mformat", "-C", "-i", path, "-T", str(sectors),
              "-h", "16", "-s", "63", "::")
    return path


def qemu_cmd(args, floppy, serial_log):
    cmd = [QEMU, "-M", args.machine, "-m", str(args.mem),
           "-cpu", args.cpu,
           "-display", "none", "-monitor", "none", "-no-reboot",
           "-serial", "file:" + serial_log,
           "-boot", "a",
           "-fda", floppy]
    for role in args.role:
        name, _, path = role.partition("=")
        if name == "blk":
            img = path or os.path.join(BUILD, "blk0.img")
            make_fat_image(img, args.disk_sectors)
            cmd += ["-drive", f"file={img},format=raw,if=virtio,cache=writeback"]
        elif name == "scsi":
            img = path or os.path.join(BUILD, "scsi0.img")
            make_fat_image(img, args.disk_sectors)
            cmd += ["-device", "virtio-scsi-pci,id=scsi0"]
            cmd += ["-drive", f"id=sd0,file={img},format=raw,if=none"]
            cmd += ["-device",
                    "scsi-hd,drive=sd0,bus=scsi0.0,channel=0,scsi-id=0,lun=0"]
        elif name == "rng":
            cmd += ["-device", "virtio-rng-pci"]
        elif name:
            raise SystemExit("unknown role " + name)
    cmd += args.extra
    return cmd


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--role", action="append", default=[],
                    help="blk[=path] / scsi[=path] / rng (repeatable)")
    ap.add_argument("--file", action="append", default=[],
                    help="hostfile[:dosname] to copy onto the floppy")
    ap.add_argument("--from-fd", action="append", default=[],
                    help="pull an extra file out of the FreeDOS boot image")
    ap.add_argument("--config")
    ap.add_argument("--autoexec")
    ap.add_argument("--run", help="command line for AUTOEXEC.BAT (if no --autoexec)")
    ap.add_argument("--echo", action="append", default=[],
                    help="extra ECHO lines for AUTOEXEC.BAT")
    ap.add_argument("--timeout", type=int, default=90)
    ap.add_argument("--mem", type=int, default=32)
    ap.add_argument("--cpu", default="pentium")
    ap.add_argument("--machine", default="pc")
    ap.add_argument("--disk-sectors", type=int, default=16384)
    ap.add_argument("--floppy", default=os.path.join(BUILD, "dostest.img"))
    ap.add_argument("--serial", default=os.path.join(BUILD, "serial.log"))
    ap.add_argument("--extra", action="append", default=[],
                    help="extra QEMU arguments (repeatable, split on spaces)")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()
    args.extra = [x for e in args.extra for x in e.split()]

    files = []
    for spec in args.file:
        host, _, name = spec.partition(":")
        files.append((host, name or os.path.basename(host)))

    config = args.config
    if config is None:
        config = ("SET DOSDIR=A:\\FREEDOS\r\n"
                  "SHELL=A:\\FREEDOS\\BIN\\COMMAND.COM A:\\FREEDOS\\BIN /E:512 /P\r\n"
                  "FILES=30\r\nBUFFERS=10\r\nLASTDRIVE=Z\r\n")
    autoexec = args.autoexec
    if autoexec is None:
        lines = ["@echo off", "SET PATH=A:\\;A:\\FREEDOS\\BIN",
                 "ECHO VIRTIO9X TEST BOOT OK"]
        for e in args.echo:
            lines.append("ECHO " + e)
        if args.run:
            lines.append(args.run)
            lines.append("ECHO TEST-EXIT-CODE %ERRORLEVEL%")
        lines.append("ECHO DONE")
        autoexec = "\r\n".join(lines) + "\r\n"

    os.makedirs(BUILD, exist_ok=True)
    if os.path.exists(args.serial):
        os.unlink(args.serial)
    build_floppy(args.floppy, files, config, autoexec, args.from_fd)
    print(f"[harness] floppy: {args.floppy}")

    cmd = qemu_cmd(args, args.floppy, args.serial)
    if not args.quiet:
        print("[harness] " + " ".join(cmd))
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE, text=True)
    deadline = time.time() + args.timeout
    text = ""
    while time.time() < deadline:
        if proc.poll() is not None:
            break
        time.sleep(0.5)
        if os.path.exists(args.serial):
            with open(args.serial, "r", errors="replace") as f:
                text = f.read()
            if "DONE" in text:
                break
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    if os.path.exists(args.serial):
        with open(args.serial, "r", errors="replace") as f:
            text = f.read()
    print("=================== COM1 ===================")
    print(text.replace("\r", ""))
    print("============================================")
    if not args.keep:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
