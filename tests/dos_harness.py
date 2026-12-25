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

    blk[=path]         virtio-blk-pci   (default path: build/blk0.img)
    scsi[=path]        virtio-scsi-pci + one scsi-hd 0:0:0
    rng                virtio-rng-pci
    serial[=sock]      virtio-serial-pci + one virtconsole
    9p=DIR             virtio-9p-pci on a host directory (-virtfs)
    virtiofs[=DIR]     vhost-user-fs-pci + virtiofsd serving DIR
    input[=what]       virtio-input (mouse, tablet or keyboard; modern only)

A test of the `input` role needs events, and a headless guest cannot produce
any, so they are injected from the host with --inject-input - sent as soon as
the guest's driver says it is listening (--inject-marker).

Example:
    tests/dos_harness.py --role blk --role scsi --role rng \\
        --file build/vprobe.exe --run vprobe.exe --timeout 120

    tests/dos_harness.py --role input=mouse \\
        --file build/vinput.exe --run VINPUT.EXE \\
        --inject-input rel:x=5 --inject-input rel:y=-3 \\
        --inject-input btn:left=1 --inject-input btn:left=0
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD = os.path.join(ROOT, "build")
FD_BOOT = os.environ.get("FD_BOOT", os.path.expanduser("~/dl/fd/144m/x86BOOT.img"))
FD_BOOT_DIR = "/FREEDOS/BIN"
MTOOLS = os.environ.get("MTOOLS_DIR", os.path.expanduser("~/tools/sysroot/usr/bin"))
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


def write_dos_text(path, content):
    """Write a DOS text file: every line ends in CRLF, whatever the input
    used (the batch/config files must not end up with CR CR LF)."""
    if content.startswith("@") and os.path.exists(content[1:]):
        with open(content[1:]) as f:
            content = f.read()
    content = content.replace("\r\n", "\n").replace("\r", "\n")
    content = content.replace("\n", "\r\n")
    with open(path, "wb") as f:
        f.write(content.encode("latin-1"))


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
        write_dos_text(cfgpath, config)
        mtool("mcopy", "-i", out, "-o", cfgpath, "::/FDCONFIG.SYS")
    if autoexec is not None:
        apath = os.path.join(BUILD, "tmp-autoexec.bat")
        write_dos_text(apath, autoexec)
        mtool("mcopy", "-i", out, "-o", apath, "::/AUTOEXEC.BAT")

    for host, dosname in files:
        # An 8.3 name is what a DOS batch file can actually call: a longer one
        # is stored as an LFN with a mangled short name (MOUSET~1.EXE), and
        # unless the guest's LFN support is on, `MOUSTEST.EXE` in AUTOEXEC then
        # fails with "Bad command or filename".  Say so here rather than
        # leaving a test to wonder why the program never ran.
        base, _, ext = dosname.partition(".")
        if len(base) > 8 or len(ext) > 3:
            print("[harness] warning: %s is not an 8.3 name; the guest will "
                  "see it as a mangled short name (pass host.dos:NAME.EXT to "
                  "pin it)" % dosname)
        mtool("mcopy", "-i", out, "-o", host, "::/" + dosname)
    return out


def make_disk_image(path, sectors, force=True, copies=(), partitioned=True,
                    part_lba=2048):
    """A test disk: either an MBR with one FAT16 partition (the realistic
    case) or a plain superfloppy.  mtools' own boot sector is deliberately
    not used as-is: its boot code area happens to look like a partition
    table, which even confuses the FreeDOS kernel (it reports a bogus
    partition), so the boot code is zeroed except for the BPB."""
    import struct

    if force and os.path.exists(path):
        os.unlink(path)
    if not os.path.exists(path):
        with open(path, "wb") as f:
            f.truncate(sectors * 512)

    if partitioned:
        with open(path, "r+b") as f:
            f.seek(0x1BE)
            start = part_lba
            count = sectors - part_lba
            f.write(bytes([0x80, 0x01, 0x01, 0x00, 0x06, 0xFE, 0x3F, 0x20]) +
                    struct.pack("<II", start, count))
            f.seek(510)
            f.write(b"\x55\xaa")
        fs = f"{path}@@{part_lba * 512}"
        mtool("mformat", "-i", fs, "-T", str(sectors - part_lba),
              "-h", "16", "-s", "63", "::")
    else:
        fs = path
        mtool("mformat", "-C", "-i", fs, "-T", str(sectors),
              "-h", "16", "-s", "63", "::")

    # sanitise the boot sector's boot code (keep the BPB and the signature)
    with open(path, "r+b") as f:
        base = part_lba * 512 if partitioned else 0
        f.seek(base)
        sec = bytearray(f.read(512))
        for i in range(3, 0x0B):            # boot code before the BPB
            sec[i] = 0
        for i in range(0x3E, 0x1BE):        # boot code after the extended BPB
            sec[i] = 0
        sec[510] = 0x55
        sec[511] = 0xAA
        f.seek(base)
        f.write(bytes(sec))
        if partitioned:
            # the volume's own hidden-sector count has to match
            f.seek(base + 0x1C)
            f.write(struct.pack("<I", part_lba))

    for host, dosname in copies:
        mtool("mcopy", "-i", fs, "-o", host, "::/" + dosname)
    return path


def both32(v):
    """ISO-9660 stores numbers twice: little endian, then big endian."""
    return struct.pack("<I", v) + struct.pack(">I", v)


def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def make_iso(path, volume_id="VIRTIO9X-CD", filename="HELLO.TXT",
             content=b"hello from a virtio-scsi CD-ROM\r\n"):
    """A small but *real* ISO-9660 image.

    Built here rather than with genisoimage/xorriso because the test must not
    depend on either being installed, and because what the CD-ROM driver is
    checked against is a property of the image (the volume descriptor at
    sector 16, the volume's block count) - so the test owns the image.

        sector 16  primary volume descriptor
        sector 17  volume descriptor set terminator
        sector 18  L path table
        sector 19  M path table
        sector 20  root directory
        sector 21  the file's data

    A CD's logical block is 2048 bytes, and the driver reads it in those
    units; the volume's block count in the PVD is what IOCTL 8 has to agree
    with, which is how a driver that assumed 512 byte sectors is caught.
    """
    import struct

    BLK = 2048
    total = 24                      # volume space size, in 2048 byte blocks
    root_lba, pt_lba, file_lba = 20, 18, 21

    def dirent(name, lba, size, flags):
        e = bytearray(33 + len(name) + (1 if len(name) % 2 == 0 else 0))
        e[0] = len(e)
        e[2:10] = both32(lba)
        e[10:18] = both32(size)
        e[18:25] = bytes([126, 12, 25, 5, 40, 0, 0])   # 2026-12-25 05:40:00
        e[25] = flags
        e[28:32] = both16(1)
        e[32] = len(name)
        e[33:33 + len(name)] = name
        return bytes(e)

    root = dirent(b"\x00", root_lba, BLK, 2) + dirent(b"\x01", root_lba, BLK, 2)
    root += dirent(filename.encode("ascii") + b";1", file_lba,
                   len(content), 0)
    root += b"\x00" * (BLK - len(root))

    pt = bytearray()
    pt += bytes([1, 0]) + struct.pack("<I", root_lba) + struct.pack("<H", 1)
    pt += b"\x00\x00"
    pt_l = bytes(pt)
    pt_m = bytes([1, 0]) + struct.pack(">I", root_lba) + struct.pack(">H", 1) + b"\x00\x00"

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
    pvd[132:140] = both32(len(pt_l))
    pvd[140:144] = struct.pack("<I", pt_lba)
    pvd[148:152] = struct.pack(">I", pt_lba + 1)
    pvd[156:190] = dirent(b"\x00", root_lba, BLK, 2)
    pvd[190:318] = volume_id.encode("ascii")[:128].ljust(128)
    pvd[318:446] = b"virtio9x".ljust(128)
    pvd[574:702] = b"virtio9x DOS test rig".ljust(128)
    pvd[813:830] = b"2026122505400000\x00"
    pvd[830:847] = b"2026122505400000\x00"
    pvd[863] = 1

    img = bytearray(BLK * total)
    img[16 * BLK:17 * BLK] = bytearray(pvd)
    term = bytearray(BLK)
    term[0] = 0xFF
    term[1:6] = b"CD001"
    term[6] = 1
    img[17 * BLK:18 * BLK] = term
    img[pt_lba * BLK:pt_lba * BLK + len(pt_l)] = pt_l
    img[(pt_lba + 1) * BLK:(pt_lba + 1) * BLK + len(pt_m)] = pt_m
    img[root_lba * BLK:(root_lba + 1) * BLK] = root
    img[file_lba * BLK:file_lba * BLK + len(content)] = content
    with open(path, "wb") as f:
        f.write(bytes(img))
    return path


def make_4k_disk(path, blocks4k, copies=(), sector_size=512):
    """A disk whose *logical block* is 4096 bytes (a "4Kn" disk).

    The device counts in 4096 byte blocks and DOS counts in 512 byte sectors,
    so a driver for one has to translate; the volume's own BPB says which unit
    the *file system* uses.  A real 4Kn disk ships a FAT whose sectors are
    4096 as well, and that is the volume this rig cannot boot: measured, the
    FreeDOS kernel hangs at device init on a FAT with 4096 byte sectors (see
    STATUS.md), so the test's volume says 512 - legal on any block device, and
    exactly what the driver's block translation is for.  A driver that assumed
    512-byte *device* blocks would read sector 0 out of the wrong block and
    hand DOS a boot sector that is not one.  sector_size=4096 builds the other
    volume, the one the driver refuses with a log line."""
    if os.path.exists(path):
        os.unlink(path)
    with open(path, "wb") as f:
        f.truncate(blocks4k * 4096)
    if sector_size == 512:
        # blocks4k * 8 sectors of 512 bytes is the same 4096 byte blocks
        mtool("mformat", "-i", path, "-T", str(blocks4k * 8), "::")
    else:
        mtool("mformat", "-i", path, "-M", str(sector_size),
              "-T", str(blocks4k), "::")
    # the boot code area happens to look like a partition table on some
    # builds; the block driver decides "volume or table" from it, so keep
    # only the BPB and the signature (the same sanitising make_disk_image
    # does for its 512 byte disks)
    with open(path, "r+b") as f:
        sec = bytearray(f.read(512))
        for i in range(3, 0x0B):
            sec[i] = 0
        for i in range(0x3E, 0x1BE):
            sec[i] = 0
        sec[510] = 0x55
        sec[511] = 0xAA
        f.seek(0)
        f.write(bytes(sec))
    for host, dosname in copies:
        mtool("mcopy", "-i", path, "-o", host, "::/" + dosname)
    return path


def qemu_cmd(args, floppy, serial_log, disk_copies=()):
    cmd = [QEMU, "-M", args.machine, "-m", str(args.mem),
           "-cpu", args.cpu,
           "-display", "none", "-monitor", "unix:" + args.mon + ",server,nowait",
           "-no-reboot",
           "-serial", "file:" + serial_log,
           "-boot", "a",
           "-fda", floppy]
    if (args.qmp or args.hotplug_blk or args.hotplug_scsi or args.hotplug_net
            or args.inject_input):
        # --inject-input needs QMP too: that is how the events reach the
        # device, and a run without a QMP socket would silently inject nothing
        if os.path.exists(args.qmp or "/tmp/qmp.sock"):
            os.unlink(args.qmp or "/tmp/qmp.sock")
        cmd += ["-qmp", "unix:" + (args.qmp or "/tmp/qmp.sock") + ",server,nowait"]
    # On q35 there is no `pci.0` to hot-plug into: `device_add` onto `pcie.0`
    # is refused ("Bus 'pcie.0' does not support hotplugging"), so every
    # hot-plugged device needs a root port - which has to exist *before* the
    # firmware runs, because firmware is what gives a bridge its bus numbers.
    # One port for the disks, one for the network card.
    hp_bus = None
    if (args.machine.startswith("q35")
            and any([args.hotplug_blk, args.hotplug_scsi, args.hotplug_net])):
        cmd += ["-device", ("pcie-root-port,id=hp_disk,bus=pcie.0,"
                             "chassis=1,slot=1")]
        cmd += ["-device", ("pcie-root-port,id=hp_net,bus=pcie.0,"
                             "chassis=1,slot=2")]
        hp_bus = "hp_disk"
    args.hp_bus = hp_bus
    args.hp_net_bus = "hp_net" if hp_bus else None
    if args.hotplug_blk:
        # the disk is attached after the firmware has finished enumerating
        # PCI, so the BIOS never sees it (see the note in vblk_drv.c)
        img = os.path.join(BUILD, "hp0.img")
        make_disk_image(img, args.disk_sectors, copies=disk_copies,
                        partitioned=not args.superfloppy)
        cmd += ["-drive", f"id=hp0,file={img},format=raw,if=none"]
    if args.hotplug_net:
        cmd += ["-netdev", "user,id=n0"]
    if args.hotplug_scsi == "cd":
        iso = os.path.join(BUILD, "hpcd.iso")
        make_iso(iso)
        cmd += ["-drive", f"id=hpscsi,file={iso},format=raw,if=none"]
    elif args.hotplug_scsi == "4k":
        img = os.path.join(BUILD, "hp4k.img")
        blocks = max(2048, int(args.disk_sectors * 512 / 4096))
        make_4k_disk(img, blocks, copies=disk_copies)
        cmd += ["-drive", f"id=hpscsi,file={img},format=raw,if=none"]
    elif args.hotplug_scsi:
        img = os.path.join(BUILD, "hpscsi.img")
        make_disk_image(img, args.disk_sectors, copies=disk_copies,
                        partitioned=not args.superfloppy)
        cmd += ["-drive", f"id=hpscsi,file={img},format=raw,if=none"]
    for role in args.role:
        name, _, path = role.partition("=")
        if name == "blk":
            img = path or os.path.join(BUILD, "blk0.img")
            make_disk_image(img, args.disk_sectors, copies=disk_copies,
                            partitioned=not args.superfloppy)
            cmd += ["-drive", f"file={img},format=raw,if=virtio,cache=writeback"]
        elif name == "scsi":
            img = path or os.path.join(BUILD, "scsi0.img")
            make_disk_image(img, args.disk_sectors, copies=disk_copies,
                            partitioned=not args.superfloppy)
            cmd += ["-device", "virtio-scsi-pci,id=scsi0"]
            cmd += ["-drive", f"id=sd0,file={img},format=raw,if=none"]
            cmd += ["-device",
                    "scsi-hd,drive=sd0,bus=scsi0.0,channel=0,scsi-id=0,lun=0"]
        elif name == "scsi-cd":
            # a CD-ROM: the same virtio-scsi controller with a *scsi-cd* on it,
            # which is where 2048 byte logical blocks come from.  The image is
            # a real ISO-9660 volume built by this rig, so the volume
            # descriptor the driver reads back is the rig's own answer.
            iso = path or os.path.join(BUILD, "cd0.iso")
            if not path or not os.path.exists(iso):
                make_iso(iso)
            cmd += ["-device", "virtio-scsi-pci,id=cdscsi"]
            cmd += ["-drive", f"id=cd0,file={iso},format=raw,if=none"]
            cmd += ["-device",
                    "scsi-cd,drive=cd0,bus=cdscsi.0,channel=0,scsi-id=0,lun=0"]
        elif name == "scsi4k":
            # a 4Kn disk: logical blocks of 4096.  The volume's BPB says 4096
            # sectors too, which is what makes it mountable at all; the
            # driver's job is to notice the device's block length and count
            # in it instead of assuming 512.
            img = path or os.path.join(BUILD, "scsi4k.img")
            blocks = max(2048, int(args.disk_sectors * 512 / 4096))
            make_4k_disk(img, blocks, copies=disk_copies)
            cmd += ["-device", "virtio-scsi-pci,id=scsi4k0"]
            cmd += ["-drive", f"id=sd4k,file={img},format=raw,if=none"]
            cmd += ["-device",
                    ("scsi-hd,drive=sd4k,bus=scsi4k0.0,channel=0,scsi-id=0,"
                     "lun=0,logical_block_size=4096,physical_block_size=4096")]
        elif name == "rng":
            cmd += ["-device", "virtio-rng-pci"]
        elif name == "serial":
            # virtio-console on a host socket: the guest writes to VIRTCON$ and
            # reads what comes back, and --serial-peer answers every line
            if args.serial_file:
                # one-way: whatever the guest writes lands in a file, which is
                # the quickest way to tell "the guest never sent it" from "the
                # peer/socket side lost it"
                if os.path.exists(args.serial_file):
                    os.unlink(args.serial_file)
                cmd += ["-device", "virtio-serial-pci"]
                cmd += ["-chardev", f"file,id=hv0,path={args.serial_file}"]
            else:
                sock = path or os.path.join(BUILD, "v9xserial.sock")
                if os.path.exists(sock):
                    os.unlink(sock)
                cmd += ["-device", "virtio-serial-pci"]
                cmd += ["-chardev", f"socket,id=hv0,path={sock},server,nowait"]
            # virtconsole is the natural pairing for a guest that does not
            # negotiate MULTIPORT: port 0, queues 0/1, raw bytes.  Whether the
            # host side also needs a virtserialport is still open - the guest
            # writes are not reaching the chardev yet (see STATUS.md).
            cmd += ["-device", "virtconsole,chardev=hv0"]
        elif name == "9p":
            # virtio-9p: a host directory, mounted under `mount_tag` (a 9P2000.L
            # client attaches with aname = the tag, which the device also
            # publishes in its configuration space)
            share = path or "/tmp/v9xshare"
            os.makedirs(share, exist_ok=True)
            cmd += ["-virtfs",
                    "local,path=%s,mount_tag=host0,security_model=none" % share]
        elif name == "9p1":
            # the same host share, on a *modern-only* virtio-9p function: no
            # legacy I/O window at all, so only a driver with the virtio 1.0
            # transport can reach it (V9PFAT.SYS, and the reason it asks for a
            # non-transitional device is in dos/9p/v9pfat_drv.c)
            share = path or "/tmp/v9xshare"
            os.makedirs(share, exist_ok=True)
            cmd += ["-fsdev",
                    "local,id=fs1,path=%s,security_model=none" % share,
                    "-device", "virtio-9p-pci-non-transitional,fsdev=fs1,mount_tag=host0"]
        elif name == "gpu":
            # virtio-gpu, and the choice of *which* function is the point:
            # `vga` (the default) is virtio-vga - the same control queue with
            # a VGA compatibility window and a video BIOS of its own, so this
            # one device is both the console DOS boots on and the display the
            # driver takes over.  With `-vga none` it is also the machine's
            # only display, which is what makes the QMP screenshot show
            # exactly what our driver put on the scanout (there is no second
            # console to pick).  `pci` is the plain virtio-gpu-pci function,
            # for when the guest is expected to have no VGA at all.
            # `gl` and `gl-pci` are the 3D-capable functions (virtio-vga-gl /
            # virtio-gpu-gl-pci), i.e. the same control queue with a capset
            # behind it: what VGPU.EXE's `3D` option asks about and what a 3D
            # front end (a virgl/venus client) would end up using.  They need
            # the host to have a GL implementation (QEMU's egl-headless wants a
            # DRM render node), so on a host without one they do not come up at
            # all - which is a property of the *host*, and the reason the
            # driver's capset probe is a probe and not an assumption.
            what = path or "vga"
            if what == "pci":
                cmd += ["-device", "virtio-gpu-pci,id=g0"]
            elif what == "gl-pci":
                cmd += ["-display", "egl-headless",
                        "-device", "virtio-gpu-gl-pci,id=g0"]
            elif what == "gl":
                cmd += ["-vga", "none", "-display", "egl-headless",
                        "-device", "virtio-vga-gl,id=g0"]
            else:
                cmd += ["-vga", "none", "-device", "virtio-vga,id=g0"]
        elif name == "input":
            # virtio-input is modern-only (no legacy I/O BAR at all: QEMU's
            # virtio-mouse-pci has disable-legacy=on), so the DOS driver needs
            # the virtio 1.0 transport.  `mouse` is the relative device (what
            # a DOS mouse driver wants), `tablet` the absolute one.
            what = path or "mouse"
            dev = {"mouse": "virtio-mouse-pci",
                   "tablet": "virtio-tablet-pci",
                   "keyboard": "virtio-keyboard-pci"}.get(what)
            if not dev:
                raise SystemExit("input role: mouse, tablet or keyboard")
            cmd += ["-device", dev]
        elif name == "virtiofs":
            # virtio-fs: a host directory served by virtiofsd over vhost-user.
            # Two QEMU pieces: the vhost-user socket, and the device with the
            # tag the guest attaches to.  virtio-fs is modern-only as well.
            share = path or "/tmp/v9xshare"
            os.makedirs(share, exist_ok=True)
            sock = os.path.join(BUILD, "vhostfs.sock")
            if os.path.exists(sock):
                os.unlink(sock)
            cmd += ["-chardev", "socket,id=vfs0,path=%s" % sock,
                    "-device", "vhost-user-fs-pci,chardev=vfs0,tag=hostfs"]
            start_virtiofsd(sock, share)
        elif name:
            raise SystemExit("unknown role " + name)
    cmd += args.extra
    return cmd


VIRTIOFSD = os.environ.get("VIRTIOFSD",
                        os.path.expanduser("~/tools/virtiofsd/virtiofsd"))


def start_virtiofsd(sockpath, sharedir):
    """Start virtiofsd for the `virtiofs` role, and wait for its socket.

    virtio-fs is a vhost-user device: QEMU does not serve the share itself, a
    separate virtiofsd process does, over a Unix socket.  virtiofsd creates
    the socket and the guest's FUSE traffic goes to it; QEMU is the *client*
    side of that socket, so the daemon has to be listening before QEMU starts.

    The daemon needs the FUSE device (/dev/fuse) and the share directory; if
    either is missing the guest simply sees a device that never answers, so
    the harness says so here rather than letting the test look mysterious.
    """
    exe = VIRTIOFSD if os.path.exists(VIRTIOFSD) else shutil.which("virtiofsd")
    if not exe:
        print("[harness] virtiofsd not found (set VIRTIOFSD or install it): "
              "the virtio-fs role will not work")
        return None
    if not os.path.exists("/dev/fuse"):
        print("[harness] /dev/fuse is missing: virtiofsd cannot serve a share")
        return None
    if os.path.exists(sockpath):
        os.unlink(sockpath)
    proc = subprocess.Popen([exe, "--socket-path=" + sockpath,
                             "--shared-dir=" + sharedir,
                             "--sandbox", "none",
                             "--cache", "never"],
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE, text=True)
    for _ in range(100):
        if os.path.exists(sockpath):
            print("[harness] virtiofsd serving %s on %s" % (sharedir, sockpath))
            return proc
        if proc.poll() is not None:
            err = (proc.stderr.read() or "").strip().splitlines()
            print("[harness] virtiofsd exited: %s" % (err[-1] if err else "?"))
            return None
        time.sleep(0.1)
    print("[harness] virtiofsd did not create %s" % sockpath)
    return proc


def inject_input(sockpath, specs, quiet=False):
    """Push input events into the guest over QMP (the `input` role).

    virtio-input is the one device a headless test cannot drive by itself: no
    DOS program can move the host's mouse.  So the events a real mouse would
    produce are injected here, the device hands them to the driver through its
    event queue, and the driver's COM1 log is the evidence.  The mini-language
    is one event per --inject-input, the same one tests/win9x_deploy.py uses:

        rel:x=5   rel:y=-3     relative motion (a virtio-mouse)
        abs:x=800 abs:y=600    an absolute position (a virtio-tablet)
        btn:left=1 btn:left=0  a button press / release
        key:a=1   key:enter=0  a key press / release (QEMU qcodes)

    A SYN is not needed: the device adds EV_SYN for each report itself.
    """
    evs = []
    for spec in specs:
        kind, _, val = spec.partition(":")
        name, _, num = val.partition("=")
        down = "true" if num == "1" else "false"
        if kind == "abs":
            evs.append('{"type":"abs","data":{"axis":"%s","value":%d}}'
                       % (name, int(num)))
        elif kind == "rel":
            evs.append('{"type":"rel","data":{"axis":"%s","value":%d}}'
                       % (name, int(num)))
        elif kind == "btn":
            evs.append('{"type":"btn","data":{"down":%s,"button":"%s"}}'
                       % (down, name))
        elif kind == "key":
            evs.append('{"type":"key","data":{"down":%s,"key":'
                       '{"type":"qcode","data":"%s"}}}' % (down, name))
        else:
            print("[harness] inject-input: cannot read %r" % spec)
            return
    try:
        out = qmp_cmd(sockpath,
                      '{"execute":"input-send-event","arguments":{"events":[%s]}}'
                      % ",".join(evs))
    except OSError as e:
        print("[harness] inject-input: QMP %s: %s" % (sockpath, e))
        return
    if not quiet:
        print("[harness] injected %s -> %s" % (specs, out))


def inject_input_after(sockpath, serial_log, marker, specs, timeout=90.0,
                       stagger=0.4, quiet=False):
    """Wait for the guest to say it is listening, then inject the events.

    Timing a virtio-input test by wall clock is fragile: the events have to
    arrive *after* the driver posted its buffer, or the device drops them (a
    buffer is posted once the driver is up, and the guest's own boot time
    varies).  So the driver prints a marker line right after posting (VINPUT.EXE
    prints "VINPUT: polling"), this thread waits for it in the COM1 log, and
    only then pushes the events one by one.  The timeout keeps a guest that
    never gets there from hanging the whole run.
    """
    import threading

    def run():
        deadline = time.time() + timeout
        seen = False
        while time.time() < deadline:
            if os.path.exists(serial_log):
                try:
                    with open(serial_log, "r", errors="replace") as f:
                        if marker in f.read():
                            seen = True
                            break
                except OSError:
                    pass
            time.sleep(0.2)
        if not seen:
            print("[harness] %r never appeared: injecting anyway" % marker)
        else:
            time.sleep(0.3)
        for spec in specs:
            inject_input(sockpath, [spec], quiet)
            time.sleep(stagger)

    t = threading.Thread(target=run, daemon=True)
    t.start()
    return t


def serial_peer(sockpath, timeout, quiet=False):
    """Answer whatever the guest writes to VIRTCON$, line by line.

    This is the host half of the virtio-console test: the guest writes a line
    (VSERTEST), this reads it and replies, and the guest's read is what proves
    both directions and both virtqueues.  It runs as a thread while QEMU runs.
    """
    import socket as _socket
    import threading

    def run():
        deadline = time.time() + timeout
        conn = None
        while time.time() < deadline and conn is None:
            try:
                conn = _socket.socket(_socket.AF_UNIX, _socket.SOCK_STREAM)
                conn.settimeout(max(1.0, deadline - time.time()))
                conn.connect(sockpath)
            except OSError:
                if conn:
                    conn.close()
                conn = None
                time.sleep(0.2)
        if conn is None:
            if not quiet:
                print("[peer] could not connect to %s" % sockpath)
            return
        buf = b""
        try:
            while time.time() < deadline:
                try:
                    data = conn.recv(256)
                except _socket.timeout:
                    break
                if not data:
                    break
                buf += data
                while b"\n" in buf:
                    line, _, buf = buf.partition(b"\n")
                    line = line.strip()
                    if not line:
                        continue
                    reply = b"V9X-PONG " + line + b"\r\n"
                    if not quiet:
                        print("[peer] got %r -> %r" % (line, reply.strip()))
                    conn.sendall(reply)
        finally:
            conn.close()

    t = threading.Thread(target=run, daemon=True)
    t.start()
    return t


def monitor_cmd(sockpath, command):
    """Talk to QEMU's human monitor (no JSON in the way)."""
    import socket as _s
    import time as _t

    s = _s.socket(_s.AF_UNIX, _s.SOCK_STREAM)
    s.settimeout(0.3)
    s.connect(sockpath)
    out = b""
    time.sleep(0.2)
    try:
        out += s.recv(65536)                # banner and first prompt
    except Exception:
        pass
    s.sendall((command + "\n").encode())
    deadline = _t.time() + 3.0
    while _t.time() < deadline:
        try:
            chunk = s.recv(65536)
            if not chunk:
                break
            out += chunk
            if command in out.decode(errors="replace").split("\n")[0:3]:
                pass
        except Exception:
            if out.count(b"(qemu)") >= 2:
                break
            if b"(qemu)" in out and len(out) > 200:
                break
    s.close()
    lines = []
    for line in out.decode(errors="replace").splitlines():
        if "(qemu)" in line or not line.strip():
            continue
        if line.startswith("QEMU ") and "monitor" in line:
            continue
        lines.append(line)
    return "\n".join(lines)


def qmp_cmd(sockpath, command):
    """One QMP command; returns the reply line, error or not.

    QMP answers a *rejected* command with `{"error": ...}` and does not raise,
    so every caller has to look at what came back - the hotplug callers do it
    in hotplugged() below.
    """
    import socket as _s

    s = _s.socket(_s.AF_UNIX, _s.SOCK_STREAM)
    s.settimeout(10)
    s.connect(sockpath)
    f = s.makefile("rwb", buffering=0)
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()
    f.write((command + "\n").encode())
    r = f.readline()
    s.close()
    return r


def hotplugged(what, reply):
    """Say whether a `device_add` really added anything.

    This is not pedantry: on q35 `device_add` onto `pcie.0` is refused with
    `Bus 'pcie.0' does not support hotplugging`, QMP returned that as an error
    object, and the harness printed "hotplugged virtio-blk" anyway - so the
    guest's "0 virtio function(s)" looked like a driver bug while the disk had
    never been attached.  A hotplug that did not happen is a *rig* failure and
    the log has to say so in those words.
    """
    text = reply.decode(errors="replace") if isinstance(reply, bytes) else str(reply)
    if '"error"' in text:
        print("[harness] HOTPLUG FAILED for %s: %s" % (what, text.strip()))
        return False
    print("[harness] hotplugged %s" % what)
    return True


def capture_screen(sockpath, out):
    """Ask QEMU for a screen dump through QMP (headless debugging aid)."""
    import socket as _s

    s = _s.socket(_s.AF_UNIX, _s.SOCK_STREAM)
    s.settimeout(10)
    s.connect(sockpath)
    f = s.makefile("rwb", buffering=0)
    f.readline()                                    # greeting
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.readline()
    f.write(('{"execute":"screendump","arguments":{"filename":"%s"}}\n' % out).encode())
    f.readline()
    s.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--role", action="append", default=[],
                    help="blk[=path] / scsi[=path] / rng (repeatable)")
    ap.add_argument("--file", action="append", default=[],
                    help="hostfile[:dosname] to copy onto the floppy")
    ap.add_argument("--from-fd", action="append", default=[],
                    help="pull an extra file out of the FreeDOS boot image")
    ap.add_argument("--device", action="append", default=[],
                    help="add DEVICE=A:\\<name> [options] to FDCONFIG.SYS")
    ap.add_argument("--disk-copy", action="append", default=[],
                    help="hostfile[:dosname] to put on the first virtio disk")
    ap.add_argument("--config")
    ap.add_argument("--autoexec")
    ap.add_argument("--run", help="command line(s) for AUTOEXEC.BAT (if no "
                                   "--autoexec); several commands may be given, "
                                   "one per line")
    ap.add_argument("--echo", action="append", default=[],
                    help="extra ECHO lines for AUTOEXEC.BAT")
    ap.add_argument("--timeout", type=int, default=90)
    ap.add_argument("--done-marker", default="DONE",
                    help="the COM1 text that means the run is over (a test "
                         "whose program installs itself and stays resident "
                         "never returns to AUTOEXEC, so its last log line is "
                         "its own: pass something like 'NETRESULT')")
    ap.add_argument("--mem", type=int, default=32)
    ap.add_argument("--cpu", default="pentium")
    ap.add_argument("--machine", default="pc")
    ap.add_argument("--disk-sectors", type=int, default=16384)
    ap.add_argument("--superfloppy", action="store_true",
                    help="put a plain FAT filesystem on the disk instead of a partition table")
    ap.add_argument("--floppy", default=os.path.join(BUILD, "dostest.img"))
    ap.add_argument("--serial", default=os.path.join(BUILD, "serial.log"))
    ap.add_argument("--extra", action="append", default=[],
                    help="extra QEMU arguments (repeatable, split on spaces)")
    ap.add_argument("--qmp", default=None, help="QMP socket (enables screendump)")
    ap.add_argument("--hotplug-blk", action="store_true",
                    help="attach a virtio-blk disk after the firmware has enumerated PCI")
    ap.add_argument("--hotplug-net", action="store_true",
                    help="attach a virtio-net card (slirp) after firmware enumeration")
    ap.add_argument("--hotplug-scsi", nargs="?", const="hd",
                    choices=["hd", "cd", "4k"], default=None,
                    help="attach a virtio-scsi controller + a device after "
                         "firmware enumeration: hd (default, 512 byte blocks), "
                         "cd (a CD-ROM, 2048 byte blocks, with a built ISO) or "
                         "4k (a 4096 byte block disk).  It is hot-plugged so "
                         "the firmware never claims it: a device the BIOS is "
                         "driving is one whose virtqueue a driver reset "
                         "kills, and the next BIOS call to it spins forever")
    ap.add_argument("--hotplug-delay", type=float, default=0.8)
    ap.add_argument("--screendump", default=os.path.join(BUILD, "screen.png"),
                    help="where to write the guest screen at the end")
    ap.add_argument("--mon", default="/tmp/qmon.sock", help="monitor socket path")
    ap.add_argument("--regs", action="store_true",
                    help="ask QEMU for the guest CPU state when the run ends")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--serial-file", metavar="FILE",
                    help="with role serial: put the host end of the console in "
                         "this file instead of a socket (a one-way check that "
                         "the guest's writes reach QEMU at all)")
    ap.add_argument("--serial-peer", action="store_true",
                    help="answer the guest's VIRTCON$ writes (role serial)")
    ap.add_argument("--inject-input", action="append", default=[],
                    metavar="SPEC",
                    help="with role input: inject one input event (rel:x=5, "
                         "abs:x=800, btn:left=1, key:a=0); repeatable, sent "
                         "in order once the guest says it is polling")
    ap.add_argument("--inject-marker", default="VINPUT: polling",
                    help="the COM1 line that says the guest is listening")
    ap.add_argument("--inject-timeout", type=float, default=60.0,
                    help="how long to wait for --inject-marker (seconds)")
    ap.add_argument("--inject-stagger", type=float, default=0.4,
                    help="seconds between injected events")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()
    args.extra = [x for e in args.extra for x in e.split()]
    # set by qemu_cmd(): the bus a hot-plugged device goes on (q35 needs a root
    # port, and one that existed before the firmware ran)
    args.hp_bus = None
    args.hp_net_bus = None

    files = []
    for spec in args.file:
        host, _, name = spec.partition(":")
        files.append((host, name or os.path.basename(host)))

    config = args.config
    if config is None:
        config = ("SET DOSDIR=A:\\FREEDOS\n"
                  "SHELL=A:\\FREEDOS\\BIN\\COMMAND.COM A:\\FREEDOS\\BIN /E:512 /P\n"
                  "FILES=30\nBUFFERS=10\nLASTDRIVE=Z\n")
        for dev in args.device:
            config += "DEVICE=A:\\" + dev + "\n"
    autoexec = args.autoexec
    if autoexec is None:
        lines = ["@echo off", "SET PATH=A:\\;A:\\FREEDOS\\BIN",
                 "ECHO VIRTIO9X TEST BOOT OK"]
        for e in args.echo:
            lines.append("ECHO " + e)
        if args.run:
            # A run may be several commands, one per line: a test that wants the
            # harness to stop the moment the guest is finished puts
            # `SEROUT.EXE E2E-DONE` last, because a "DONE" line on COM1 is what
            # ends a run early - without it every --run test sits out its whole
            # --timeout (the guest's own screen output cannot be read headless).
            lines.extend(str(args.run).replace("\r\n", "\n").split("\n"))
            lines.append("ECHO TEST-EXIT-CODE %ERRORLEVEL%")
        lines.append("ECHO DONE")
        autoexec = "\n".join(lines) + "\n"

    os.makedirs(BUILD, exist_ok=True)
    if os.path.exists(args.serial):
        os.unlink(args.serial)
    build_floppy(args.floppy, files, config, autoexec, args.from_fd)
    print(f"[harness] floppy: {args.floppy}")

    disk_copies = []
    for spec in args.disk_copy:
        host, _, name = spec.partition(":")
        disk_copies.append((host, name or os.path.basename(host)))

    cmd = qemu_cmd(args, args.floppy, args.serial, disk_copies)
    if not args.quiet:
        print("[harness] " + " ".join(cmd))
    if args.serial_peer:
        # the host half of the virtio-console test: answer VIRTCON$ writes
        serial_peer(os.path.join(BUILD, "v9xserial.sock"), args.timeout + 30,
                    args.quiet)
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE, text=True)
    if args.inject_input:
        # virtio-input: the events come from the host, sent as soon as the
        # guest's driver says it has a buffer posted (see inject_input_after)
        inject_input_after(args.qmp or "/tmp/qmp.sock", args.serial,
                           args.inject_marker, args.inject_input,
                           args.inject_timeout, args.inject_stagger,
                           args.quiet)
    if args.hotplug_net:
        cmd += ["-netdev", "user,id=n0"]
    if args.hotplug_net:
        time.sleep(args.hotplug_delay)
        try:
            out = qmp_cmd(args.qmp or "/tmp/qmp.sock",
                    '{"execute":"device_add","arguments":{"driver":"virtio-net-pci","netdev":"n0","id":"hn0","bus":"%s","disable-legacy":"off"}}'
                    % (args.hp_net_bus or "pci.0"))
            hotplugged("virtio-net", out)
        except Exception as e:
            print("[harness] net hotplug failed:", e)
    if args.hotplug_scsi:
        time.sleep(args.hotplug_delay)
        try:
            out = qmp_cmd(args.qmp or "/tmp/qmp.sock",
                    '{"execute":"device_add","arguments":{"driver":"virtio-scsi-pci","id":"hps","bus":"%s","disable-legacy":"off"}}'
                    % (args.hp_bus or "pci.0"))
            hotplugged("virtio-scsi", out)
            time.sleep(0.3)
            if args.hotplug_scsi == "cd":
                dev = ('"driver":"scsi-cd","drive":"hpscsi","bus":"hps.0",'
                       '"channel":0,"scsi-id":0,"lun":0,"id":"hpsd"')
            elif args.hotplug_scsi == "4k":
                dev = ('"driver":"scsi-hd","drive":"hpscsi","bus":"hps.0",'
                       '"channel":0,"scsi-id":0,"lun":0,"id":"hpsd",'
                       '"logical_block_size":4096,"physical_block_size":4096')
            else:
                dev = ('"driver":"scsi-hd","drive":"hpscsi","bus":"hps.0",'
                       '"channel":0,"scsi-id":0,"lun":0,"id":"hpsd"')
            qmp_cmd(args.qmp or "/tmp/qmp.sock",
                    '{"execute":"device_add","arguments":{%s}}' % dev)
            print(f"[harness] hotplugged virtio-scsi + {args.hotplug_scsi} "
                  f"after {args.hotplug_delay}s")
        except Exception as e:
            print("[harness] scsi hotplug failed:", e)
    if args.hotplug_blk:
        time.sleep(args.hotplug_delay)
        try:
            out = qmp_cmd(args.qmp or "/tmp/qmp.sock",
                    '{"execute":"device_add","arguments":{"driver":"virtio-blk-pci","drive":"hp0","id":"hp0","bus":"%s","disable-legacy":"off"}}'
                    % (args.hp_bus or "pci.0"))
            hotplugged("virtio-blk", out)
        except Exception as e:
            print("[harness] hotplug failed:", e)

    deadline = time.time() + args.timeout
    text = ""
    while time.time() < deadline:
        if proc.poll() is not None:
            break
        time.sleep(0.5)
        if os.path.exists(args.serial):
            with open(args.serial, "r", errors="replace") as f:
                text = f.read()
            if args.done_marker and args.done_marker in text:
                break
    if args.qmp:
        try:
            capture_screen(args.qmp, args.screendump)
            print(f"[harness] screen: {args.screendump}")
        except Exception as e:
            print("[harness] screendump failed:", e)
    if args.regs:
        try:
            regs = monitor_cmd(args.mon, "info registers")
            it = monitor_cmd(args.mon, "info registers")
            print("[harness] guest cpu state (sampled twice):")
            print(regs)
            print(it)
            import re as _re
            m1 = _re.search(r"EIP=([0-9a-f]+)", regs)
            m2 = _re.search(r"EIP=([0-9a-f]+)", it)
            cs = _re.search(r"CS =([0-9a-f]+)", regs)
            if m1 and cs:
                lin = int(m1.group(1), 16) + int(cs.group(1), 16) * 16
                print(f"[harness] code at CS:EIP = {lin:#x}:")
                print(monitor_cmd(args.mon, f"x/12i {lin:#x}"))
            if m1 and m2 and m1.group(1) != m2.group(1):
                print("[harness] EIP is changing: the guest is running, not stuck")
        except Exception as e:
            print("[harness] regs failed:", e)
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
