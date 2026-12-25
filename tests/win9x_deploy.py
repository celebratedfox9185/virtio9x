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
import shutil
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
NETDIR = "WINDOWS/SYSTEM"          # DirID 11: where a 9x NIC driver lives
STARTUP = "WINDOWS/Start Menu/Programs/StartUp"
INSTANCE = "0000"
# The class name is the one the in-box SCSI.INF declares ([Version] Class=);
# the class node lives at Services\Class\<Class>\<instance> and the Enum
# instance's Driver value is "<Class>\<instance>".  This was "SCSI" (from the
# Enum\SCSI branch, which is the *CD-ROM* enumerator) - IOS iterates the
# SCSIAdapter class, so a node under a class called SCSI was never looked at.
CLASS = "SCSIAdapter"
CLASS_NET = "Net"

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
    # The disk is a test payload, not a boot volume, and that has to be said in
    # a way SeaBIOS *understands*: it tries every hard disk it finds, and a
    # plain data disk has no boot code at all (zeros), which it executes - the
    # machine runs away through memory and never reaches the real C: (this cost
    # an hour of debugging: "Booting from Hard Disk..." and then nothing, with
    # the CPU spinning in real mode in the boot sector).  `int 18h` is the BIOS
    # "this disk cannot boot, try the next device" call, so the partition flag
    # is cleared *and* that is the boot code.
    with open(path, "r+b") as f:
        f.write(b"\xcd\x18\xf4")        # int 18h; hlt
        f.seek(0x1BE)
        f.write(b"\x00")
    print("[win9x_deploy] built %s (%d MB, MBR + Fat16 + HELLO.TXT)"
          % (path, mb))
    return path


SHARE9P = os.path.join(BUILD, "share9p")


def make_share_dir(root=None, clean=False):
    """The host directory the virtio-9p tests share, byte for byte the same one
    the DOS suite uses (`tests/run_all.sh` vfat/9pfat): two levels of
    subdirectory, a long name, a plain 8.3 name, and sizes a test can check.

    The point of keeping it identical is that the two guests' logs can be read
    against the *same* expectations ("hello.txt" is 30 bytes on both), so a 9x
    run that prints the same lines is the same result, not a coincidence.
    """
    root = root or SHARE9P
    if clean:
        shutil.rmtree(root, ignore_errors=True)
    os.makedirs(os.path.join(root, "sub", "deeper"), exist_ok=True)
    files = {
        "hello.txt":            "hello from the host 9p share\r\n",
        "two.txt":              "second file\r\n",
        "README.TXT":           "plain name\r\n",
        "sub/inner.txt":        "nested\r\n",
        "sub/deeper/third.txt": "third level\r\n",
    }
    for name, text in files.items():
        with open(os.path.join(root, name), "w", newline="") as f:
            f.write(text)
    print("[win9x_deploy] share %s: %d files, 2 levels of subdirectory"
          % (root, len(files)))
    return root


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


def hive_check(where):
    """Summarise what the guest's registry says about our driver.

    The COM1 log only says whether IOS *loaded* the file; the hive says why it
    did or did not: is the class node there, is the MatchingDeviceId in it, is
    there an Enum entry pointing at the class node.  Reading it needs the VM
    stopped (a running 9x can leave the FAT mid-flight).
    """
    out = os.path.join(BUILD, "system.dat")
    mtool("mcopy", "-i", MFILE, "-o", "::/WINDOWS/SYSTEM.DAT", out)
    d = open(out, "rb").read()
    print("[hive %s] %d bytes" % (where, len(d)))
    for pat, what in ((b"VSCSI9X", "SCSI class node"),
                      (b"VNET9X", "Net class node"),
                      (b"MatchingDeviceId", "MatchingDeviceId"),
                      (b"PCI\\VEN_1AF4", "PCI id"),
                      (b"SCSI\\0000", "Enum Driver ref (scsi)"),
                      (b"Net\\0000", "Enum Driver ref (net)"),
                      (b"Enum\\PCI", "Enum\\PCI branch"),
                      (b"ndis.vxd", "NDIS.VXD (the wrapper is installed)"),
                      (b"DeviceVxDs", "DeviceVxDs")):
        print("    %-34s %d" % (what, d.count(pat)))
    return 0


def boot_log(on):
    """Turn BOOTLOG.TXT on (or off) in the guest's MSDOS.SYS.

    BOOTLOG.TXT is where 9x says which VxDs it loaded (`Loading Vxd = ...`,
    `LoadSuccess`/`LoadFailed`), which is the first thing to look at when a VxD
    does nothing.  It is written on every boot only when [Options] BootLog=1, so
    a leftover file can be badly misleading - the copies taken from this image
    were identical byte for byte across three different boots.
    """
    local = os.path.join(BUILD, "MSDOS.SYS")
    mtool("mcopy", "-i", MFILE, "-o", "::/MSDOS.SYS", local)
    text = open(local, encoding="latin-1").read()
    import re as _re
    lines = _re.split(r"\r\n|\r|\n", text)
    val = "BootLog=%d" % (1 if on else 0)
    out = []
    in_opts = False
    done = False
    for l in lines:
        s = l.strip()
        if s.startswith("[") and s.endswith("]"):
            # a new section starts: if BootLog was not found, put it at the end
            # of the [Options] section we are leaving - 98 reads the switch
            # only from inside that section (a BootLog= appended after the
            # file's padding, which is what this used to do, is not inside any
            # section and is ignored, so BOOTLOG.TXT was never rewritten and
            # every "BOOTLOG says nothing" conclusion was read off a leftover)
            if in_opts and not done:
                out.append(val)
                done = True
            in_opts = s.lower() == "[options]"
            out.append(l)
            if in_opts and not done:
                out.append(val)
                done = True
            continue
        if in_opts and s.lower().startswith("bootlog="):
            out.append(val)
            done = True
            continue
        out.append(l)
    if not done:
        out.insert(0, val)
        out.insert(0, "[Options]")
    text = "\r\n".join(out)
    open(local, "w", newline="").write(text)
    mtool("mcopy", "-i", MFILE, "-o", local, "::/MSDOS.SYS")
    print("[win9x_deploy] MSDOS.SYS: BootLog=%d (inside [Options])" % (1 if on else 0))
    return 0


def services_vxd(spec):
    """Register static VxDs the way Windows 98 actually loads them: in the
    registry, as Services\\VxD\\<name> with a `StaticVxD` file name.

    SYSTEM.INI's [386Enh] `device=` lines are the Windows 3.1/95 way, and this
    98 SE has long since migrated them: its Services\\VxD\\* keys carry 37
    `StaticVxD` values (NDIS's is "ndis.vxd,ndis2sup.vxd").  A VxD that is only
    named in SYSTEM.INI is therefore not loaded at all - which is what
    tests/win9x_console.sh found when the VxD stayed silent: C:\\BOOTLOG.TXT
    lists every VxD the system loads, and ours was not in the list.

    Registry edits need a boot to be imported, so this is a two-boot install
    like the network driver's: a .REG on the disk and a StartUp .BAT that runs
    REGEDIT /S on it.

        tests/win9x_deploy.py --services-vxd VSCON9X:VSCON9X.VXD

    The flag may be given several times in one run: every entry then goes into
    *one* .REG (and one StartUp .BAT), so a single boot can put a whole set of
    VxDs into the hive - which is what the load experiments in
    docs/win9x-vxd-load.md do (a control plus several variants, and BOOTLOG.TXT
    of the next boot says which of them the loader accepted).
    """
    return vxd_registry([spec])


def vxd_registry(specs, legacy_ini=()):
    """Write the Services\\VxD keys for `specs` (each "NAME:FILE") and the
    StartUp .BAT that imports them, as one .REG.

    `Start` is written as the one byte binary zero the DDK's own INFs use
    (`HKLM,System\\CurrentControlSet\\Services\\VxD\\SMCLIB,Start,1,00`), not as
    a dword: the in-box keys on this machine carry the byte form.
    """
    reg = os.path.join(BUILD, "V9XVXD.REG")
    text = "REGEDIT4\r\n"
    names = []
    for spec in specs:
        name, _, fname = spec.partition(":")
        name = name.upper()
        fname = fname.upper()
        names.append(name)
        text += ("\r\n[HKEY_LOCAL_MACHINE\\System\\CurrentControlSet\\Services"
                 "\\VxD\\%s]\r\n" % name)
        text += '"StaticVxD"="%s"\r\n' % fname
        text += '"Start"=hex:00\r\n'
    open(reg, "w", newline="").write(text)
    copy_to(reg, "V9XVXD.REG")
    bat = os.path.join(BUILD, "V9XVXD.BAT")
    body = "@echo off\r\n"
    for name in names:
        body += f"echo V9X: registering {name[:8]} > COM1\r\n"
    body += ("copy /y C:\\V9XVXD.REG C:\\V9XVXD.OK > COM1\r\n"
             "REGEDIT /S C:\\V9XVXD.REG\r\n")
    for name in names:
        body += (f"if exist C:\\V9XVXD.OK echo V9X: {name[:8]} registered"
                 " > COM1\r\n")
    open(bat, "w", newline="").write(body)
    copy_to(bat, f"{STARTUP}/V9XVXD.BAT")
    for name in names:
        print("[win9x_deploy] Services\\VxD\\%s queued (imported by the "
              "StartUp .BAT at the next boot)" % name)
    for fname in legacy_ini:
        system_ini_device(fname)
    return 0


def vxd_deploy(args):
    """Everything a static VxD needs, in one step: the file and the registry
    key 98 actually loads it from.

    It used to write the classic [386Enh] `device=` line as well, "so that
    neither loader can miss it" - and on 98 *both* loaders are live, so the
    VxD was loaded **twice per boot**: two `SYS_DEVICE_INIT`s, two
    _PageAllocate blocks, two posted buffers and two poll time-outs, with the
    second instance taking the device away from the first.  That is what
    tests/win9x_input.sh and tests/win9x_console.sh were reporting as "the
    device came up, no events arrived" / "PING never answered".  The registry
    is the working path on 98 (see the note in services_vxd), so it is now the
    only one this rig writes; `--vxd-deploy-ini` puts the [386Enh] line back
    for the load experiments in docs/win9x-vxd-load.md.

    `--vxd-file LOCAL:DEST` copies a file without registering it, which is how
    one run can lay down a control and several variants and then register them
    all with as many `--services-vxd` flags.
    """
    specs = []
    ini = []
    if args.system_ini_reset:
        system_ini_reset()
    for name, _, fname in [s.partition(":") for s in args.vxd_deploy or []]:
        name = name.upper()
        fname = fname.upper()
        if not args.vxd_deploy_file:
            raise SystemExit("--vxd-deploy needs --vxd-deploy-file")
        copy_to(args.vxd_deploy_file, f"{NETDIR}/{fname}")
        specs.append("%s:%s" % (name, fname))
        # Belt-and-braces is opt-in now: see the note above (and the two 9x
        # tests that were PARTIAL until the second registration went away).
        if args.vxd_deploy_ini:
            ini.append(fname)
        print("[win9x_deploy] %s -> ::/%s/%s"
              % (args.vxd_deploy_file, NETDIR, fname))
    for spec in args.vxd_file or []:
        local, _, dest = spec.partition(":")
        copy_to(local, dest)
        print("[win9x_deploy] %s -> ::/%s" % (local, dest))
    for spec in args.services_vxd or []:
        name, _, fname = spec.partition(":")
        specs.append("%s:%s" % (name.upper(), fname.upper()))
    # `interface=NAME:VXD` is the SYSTEM.INI-only arm of an experiment: same
    # file, loaded the Windows 3.1 way, so one boot can compare the two paths
    for name in args.system_ini_interface or []:
        ini.append(name.upper())
    if specs:
        vxd_registry(specs, legacy_ini=ini)
    else:
        for fname in ini:
            system_ini_device(fname)
    return 0


def system_ini_reset():
    """Take the device= lines this rig added back out of [386Enh].

    Without it, one experiment's VxD stays in the next one's boot (the file is
    on the disk, the line is in SYSTEM.INI and nothing removes it), and the
    loaded-one-by-one probe below cannot say which line produced which message.
    """
    import re as _re
    local = os.path.join(BUILD, "SYSTEM.INI")
    mtool("mcopy", "-i", MFILE, "-o", "::/WINDOWS/SYSTEM.INI", local)
    text = open(local, encoding="latin-1").read()
    out = []
    dropped = 0
    for l in _re.split(r"\r\n|\r|\n", text):
        if _re.match(r"(?i)^\s*device\s*=\s*(tst|prb|probe|vscon|vinput|"
                     r"minivxd|stubms|sdk0|filesec)", l):
            dropped += 1
            continue
        out.append(l)
    with open(local, "w", newline="") as f:
        f.write("\r\n".join(out))
    mtool("mcopy", "-i", MFILE, "-o", local, "::/WINDOWS/SYSTEM.INI")
    print("[win9x_deploy] SYSTEM.INI: dropped %d device= line(s) this rig added"
          % dropped)
    return 0


def system_ini_device(vxd):
    """Add `device=<vxd>` to [386Enh] in WINDOWS/SYSTEM.INI.

    That is how a *static* VxD is loaded on 9x: the file goes into
    WINDOWS/SYSTEM and SYSTEM.INI names it, no registry involved - which makes
    it the one 9x driver this rig can install with plain file operations.
    """
    local = os.path.join(BUILD, "SYSTEM.INI")
    mtool("mcopy", "-i", MFILE, "-o", "::/WINDOWS/SYSTEM.INI", local)
    text = open(local, encoding="latin-1").read()
    line = "device=" + vxd.upper()
    if line.lower() in text.lower():
        print("[win9x_deploy] SYSTEM.INI already names %s" % vxd)
        return 0
    # SYSTEM.INI mixes line endings (the [boot] block is LF, the rest CRLF), so
    # splitting on CRLF alone glued the first section header to the next line -
    # and the device= line then went into [drivers], where nothing reads it and
    # the VxD is never loaded.  Normalise everything to CRLF.
    import re as _re
    out = []
    done = False
    for l in _re.split(r"\r\n|\r|\n", text):
        out.append(l)
        if not done and l.strip().lower() == "[386enh]":
            out.append(line)
            done = True
    if not done:
        out += ["[386Enh]", line]
    data = "\r\n".join(out)
    with open(local, "w", newline="") as f:
        f.write(data)
    mtool("mcopy", "-i", MFILE, "-o", local, "::/WINDOWS/SYSTEM.INI")
    print("[win9x_deploy] SYSTEM.INI: [386Enh] device=%s" % vxd.upper())
    return 0


def input_event(args):
    """Push input events into the guest over QMP.

    virtio-input is how a test reaches the guest's input event path without a
    display: the events a real mouse or keyboard would produce are injected
    here, the device hands them to the driver through its event queue, and the
    driver logs them on COM1.  The mini-language is one event per --input-event:

        abs:x=100     abs:y=200      absolute pointer position
        rel:y=-1      rel:x=5        a wheel step / relative motion
        btn:left=1    btn:right=0    a button press or release
        key:a=1       key:enter=0    a key press or release (QEMU qcodes)

    A SYN is not needed: the device adds EV_SYN itself for each report.
    """
    evs = []
    for spec in args.input_event:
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
            raise SystemExit("input-event: cannot read %r" % spec)
    out = qmp('{"execute":"input-send-event","arguments":{"events":[%s]}}'
              % ",".join(evs))
    # One reply to read, and it has to be read: QEMU answers a rejected command
    # with an {"error": ...} *object* and does not raise - the same trap the DOS
    # harness's hot-plug had.  An event that was not delivered looks exactly
    # like a driver that did not see it, so a failure here is a rig failure and
    # has to say so in those words.
    if '"error"' in out:
        print("[win9x_deploy] INPUT EVENT REJECTED: %s -> %s"
              % (args.input_event, out))
        return 1
    print("[win9x_deploy] input events %s -> %s" % (args.input_event, out))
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


def multisz(strings):
    """A REGEDIT4 hex(7) blob: UTF-16LE, NUL separated, double NUL at the end."""
    body = "".join("".join("%02x," % b for b in s.encode("utf-16-le")) + "00,00,"
                   for s in strings) + "00,00,"
    return "hex(7):" + body.rstrip(",")


def regfile(path, mpd, instance, cls=CLASS):
    """The device node for the miniport, as a .REG REGEDIT4 can import.

    The value that makes it work is **MatchingDeviceId**: that is what CONFIGMG
    matches a detected device against, and only a device bound that way gets an
    Enum entry (whose `Driver` value points back at this class node) - and only
    then does IOS hear about the node and load the port driver named in
    `PortDriver`.  The first attempt wrote the *Enum entry's* vocabulary
    (HardwareID / CompatibleIDs / ClassGUID) into the class node instead: the
    values landed in the hive, the machine booted, nothing was ever bound, and
    IOS was never asked to load anything.

    The remaining values are the cosmetic set the in-box IOS port driver
    carries, read off the IDE controller's own node
    (Services\\Class\\hdc\\0000 with DevLoader=*IOS, PortDriver=ESDI_506.pdr,
    InfPath=MSHDC.INF, MatchingDeviceId=*PNP0600) with tools/dumphive.py.
    """
    # note the doubled backslashes: this is the text of a REGEDIT4 file, where
    # a lone '\' is an escape character - an unescaped PCI\VEN_... makes
    # REGEDIT drop the line silently, which is exactly how the first attempt at
    # this lost its MatchingDeviceId
    ids = ["PCI\\\\VEN_1AF4&DEV_1004&SUBSYS_00081AF4&REV_00",
           "PCI\\\\VEN_1AF4&DEV_1004&SUBSYS_00081AF4",
           "PCI\\\\VEN_1AF4&DEV_1004"]
    base = ("HKEY_LOCAL_MACHINE\\System\\CurrentControlSet\\Services\\Class"
            "\\%s\\%s" % (cls, instance))
    text = ("REGEDIT4\r\n\r\n[%s]\r\n" % base)
    text += '"MatchingDeviceId"="%s"\r\n' % ids[0]
    text += '"DriverDesc"="virtio-scsi miniport (virtio9x)"\r\n'
    text += '"DevLoader"="*IOS"\r\n'
    text += '"PortDriver"="%s"\r\n' % mpd
    text += '"ProviderName"="virtio9x"\r\n'
    text += '"InfPath"="VSCSI9X.INF"\r\n'
    text += '"InfSection"="VSCSI9X.Install"\r\n'
    text += '"Mfg"="virtio9x"\r\n'
    text += '"ConfigFlags"=dword:00000000\r\n'
    text += '"DontLoadIfConflict"="Y"\r\n'
    for i in range(1, len(ids)):
        text += "\r\n[%s\\CompatibleIDs]\r\n" % base
        text += '"%s"=""\r\n' % ids[i]
    # The Enum entry: a class node alone is not enough.  On this 9x the Enum
    # tree has no PCI branch at all (the two-boot runs left it untouched), so
    # CONFIGMG never binds the function on its own - the Enum entry is what
    # SetupX would create when the INF is installed: the device instance with
    # its hardware id and a `Driver` value pointing back at the class node.
    # (the key path takes plain backslashes, the string values take doubled
    # ones - that is the whole trick)
    bs = chr(92)
    esc = bs + bs
    hwid = ids[0].replace(esc, bs)
    enum_key = 'HKEY_LOCAL_MACHINE' + bs + 'Enum' + bs + hwid + bs + '0000'
    text += '\r\n[%s]\r\n' % enum_key
    text += '"Class"="%s"\r\n' % cls
    text += '"ClassGUID"="{4D36E97B-E325-11CE-BFC1-08002BE10318}"\r\n'
    text += '"Driver"="%s%s%s"\r\n' % (cls, esc, instance)
    text += '"HardwareID"="%s"\r\n' % ids[0]
    text += '"CompatibleIDs"="%s"\r\n' % ids[-1]
    text += '"DeviceDesc"="virtio-scsi controller (virtio9x)"\r\n'
    text += '"Mfg"="virtio9x"\r\n'
    text += '"ConfigFlags"=hex:00,00,00,00\r\n'
    text += '"Capabilities"=hex:00,00,00,00\r\n'
    open(path, "w", newline="").write(text)
    return text

def regfile_net(path, driver, instance, with_enum=True):
    r"""The device node for an NDIS miniport, as REGEDIT4 can import it.

    A network driver's node carries three groups of values, and the in-box 9x
    INFs on the 98 SE CD are the reference for all three (Intel's netm16b.inf,
    Olicom's netoce54.inf - the latter an NDIS 4.0 PCI driver, which is the
    case here):

      DevLoader  = *ndis         the NDIS wrapper loads the driver
      DeviceVxDs = VNET9X.SYS    ... this file
      NDIS MajorNdisVersion = 04, the miniport's level
      Ndi\Interfaces: LowerRange "ethernet", UpperRange "ndis3,ndis4"
                                 what the binding engine matches against

    The Enum entry is written as well, for the same reason the storage
    miniport's deploy writes one: on this machine CONFIGMG does not turn a
    detected PCI function into a bound device node on its own (see
    docs/win9x-plan.md), so the instance and the link back to the class node
    are written by hand - exactly what SetupX would create from the .INF.
    """
    # doubled backslashes: this is REGEDIT4 *text*, where a lone one is an
    # escape character and an unescaped PCI\VEN_... makes REGEDIT drop the
    # line without a word
    ids = ["PCI\\\\VEN_1AF4&DEV_1000&SUBSYS_00011AF4&REV_00",
           "PCI\\\\VEN_1AF4&DEV_1000&SUBSYS_00011AF4",
           "PCI\\\\VEN_1AF4&DEV_1000"]
    base = ("HKEY_LOCAL_MACHINE\\System\\CurrentControlSet\\Services\\Class"
            "\\%s\\%s" % (CLASS_NET, instance))
    text = "REGEDIT4\r\n\r\n[%s]\r\n" % base
    text += '"MatchingDeviceId"="%s"\r\n' % ids[0]
    text += '"DriverDesc"="virtio-net NDIS 4.0 miniport (virtio9x)"\r\n'
    text += '"DevLoader"="*ndis"\r\n'
    text += '"DeviceVxDs"="%s"\r\n' % driver
    text += '"ProviderName"="virtio9x"\r\n'
    text += '"InfPath"="VNET9X.INF"\r\n'
    text += '"InfSection"="vnet9x.ndi"\r\n'
    text += '"Mfg"="virtio9x"\r\n'
    text += '"MediaType"=dword:00000001\r\n'
    text += '"AdapterType"=dword:00000005\r\n'
    text += '"BusType"=dword:00000005\r\n'
    text += '"PlatformType"=dword:00000001\r\n'
    text += '"ConfigFlags"=dword:00000000\r\n'

    text += "\r\n[%s\\NDIS]\r\n" % base
    text += '"LogDriverName"="VNET9X"\r\n'
    text += '"MajorNdisVersion"=hex:04\r\n'
    text += '"MinorNdisVersion"=hex:00\r\n'
    text += '"MajorDriverVersion"=hex:01\r\n'
    text += '"MinorDriverVersion"=hex:00\r\n'

    text += "\r\n[%s\\Ndi]\r\n" % base
    text += '"DeviceID"="%s"\r\n' % ids[1]
    text += '"Service"="VNET9X"\r\n'

    text += "\r\n[%s\\Ndi\\Interfaces]\r\n" % base
    text += '"DefLower"="ethernet"\r\n'
    text += '"LowerRange"="ethernet"\r\n'
    text += '"DefUpper"="ndis3,ndis4"\r\n'
    text += '"UpperRange"="ndis3,ndis4"\r\n'

    text += "\r\n[%s\\Ndi\\Install]\r\n" % base
    text += '"ndis3"="vnet9x.ndis4"\r\n'
    text += '"ndis4"="vnet9x.ndis4"\r\n'
    text += '"inf"="VNET9X.INF"\r\n'

    for i in range(1, len(ids)):
        text += "\r\n[%s\\CompatibleIDs]\r\n" % base
        text += '"%s"=""\r\n' % ids[i]

    # the Enum entry: the device instance, with the `Driver` value pointing
    # back at the class node (the key path takes plain backslashes, the string
    # values take doubled ones - that is the whole trick).  --net-no-enum
    # leaves it out, which is one step of the bisection that finds what makes
    # a 9x boot fail while the node is in the hive: file only, class node,
    # class node + Enum entry.
    if not with_enum:
        open(path, "w", newline="").write(text)
        return text
    bs = chr(92)
    esc = bs + bs
    hwid = ids[0].replace(esc, bs)
    enum_key = 'HKEY_LOCAL_MACHINE' + bs + 'Enum' + bs + hwid + bs + '0000'
    text += '\r\n[%s]\r\n' % enum_key
    text += '"Class"="%s"\r\n' % CLASS_NET
    text += '"ClassGUID"="{4D36E972-E325-11CE-BFC1-08002BE10318}"\r\n'
    text += '"Driver"="%s%s%s"\r\n' % (CLASS_NET, esc, instance)
    text += '"HardwareID"="%s"\r\n' % ids[0]
    text += '"CompatibleIDs"="%s"\r\n' % ids[-1]
    text += '"DeviceDesc"="virtio-net controller (virtio9x)"\r\n'
    text += '"Mfg"="virtio9x"\r\n'
    text += '"ConfigFlags"=hex:00,00,00,00\r\n'
    text += '"Capabilities"=hex:00,00,00,00\r\n'
    open(path, "w", newline="").write(text)
    return text


def install_net(args):
    """The NDIS side of the deploy: the .SYS into WINDOWS\\SYSTEM, the class
    node and the Startup .BAT that imports it on the next boot.

    --install-net-file stops after the file copy, and --net-no-enum writes the
    class node without the Enum entry: a 9x boot that fails with the node in
    the hive is bisected with those two, because the machine has to boot for
    anything else to be measurable.
    """
    drv = os.path.basename(args.install_net or args.install_net_file).upper()
    copy_to(args.install_net or args.install_net_file, f"{NETDIR}/{drv}")
    if args.install_net_file and not args.install_net:
        print("[win9x_deploy] %s -> ::/%s/%s, no registry node written"
              % (args.install_net_file, NETDIR, drv))
        return 0
    reg = os.path.join(BUILD, "VNET9X.REG")
    regfile_net(reg, drv, args.instance, with_enum=not args.net_no_enum)
    copy_to(reg, "VNET9X.REG")
    bat = os.path.join(BUILD, "VNET9X.BAT")
    open(bat, "w", newline="").write(
        "@echo off\r\n"
        "echo V9X-NET: deploy start > COM1\r\n"
        "copy /y C:\\VNET9X.REG C:\\VNET9X.OK > COM1\r\n"
        "REGEDIT /S C:\\VNET9X.REG\r\n"
        "if exist C:\\VNET9X.OK echo V9X-NET: registry imported > COM1\r\n"
        f"echo V9X-NET: {drv} in {NETDIR} > COM1\r\n")
    copy_to(bat, f"{STARTUP}/VNET9X.BAT")
    print("[win9x_deploy] %s -> ::/%s/%s, registry import queued for the "
          "next boot (StartUp\\VNET9X.BAT)" % (args.install_net, NETDIR, drv))
    return 0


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
    # Never leave two machines fighting over the same disk image and QMP
    # sockets: a previous run that was not stopped turns up later as a stale
    # socket ("Connection refused") or as a guest that mysteriously dies, which
    # is how the first version of the miniport test reported a false failure.
    # Shut anything still running down first.
    _pid = vmid()
    if _pid and os.path.exists("/proc/%d" % _pid):
        print("[win9x_deploy] a VM (pid %d) is still running: stopping it first"
              % _pid)
        stop(args)

    # The 9x disk is the *only* bootable device: with a virtio-scsi disk
    # attached, SeaBIOS picks the virtio hard disk as its first HDD (virtio is
    # enumerated before IDE) and runs its - empty - boot sector, which is a
    # hang that looks like a broken install.  bootindex=1 on the IDE disk and a
    # high one on the test disk settle the order.
    cmd = ["qemu-system-i386", "-M", "pc", "-m", "128", "-cpu", "pentium",
           "-display", "none",
           "-serial", "file:" + SERIAL,
           "-qmp", "unix:" + QMP + ",server,nowait",
           "-monitor", "unix:" + wi.MON + ",server,nowait",
           "-drive", f"id=hd0,file={DISK},format=raw,if=none",
           "-device", "ide-hd,drive=hd0,bootindex=1"]
    for i, path in enumerate(args.virtio_scsi or []):
        if not os.path.exists(path):
            make_scsi_disk(path)
        cmd += ["-device", "virtio-scsi-pci,id=vs%02d" % i,
                "-drive", "id=vd%02d,file=%s,format=raw,if=none" % (i, path),
                "-device", "scsi-hd,drive=vd%02d,bootindex=%d" % (i, 20 + i)]
    # A virtio-net card may be attached at start-up: it is not a boot device,
    # and its QEMU option ROM is deliberately left out (romfile=) so that a
    # firmware that would otherwise try to boot from the network cannot turn
    # into a surprise boot menu.
    if args.virtio_net:
        cmd += ["-netdev", "user,id=net0",
                "-device", "virtio-net-pci,netdev=net0,romfile="]
    if args.virtio_console:
        # the console the guest driver talks to: a unix socket the test rig
        # connects to (tests/vcon_peer.py), so both directions are visible
        if os.path.exists(args.virtio_console):
            os.unlink(args.virtio_console)
        cmd += ["-chardev", "socket,id=vcon,path=%s,server=on,wait=off"
                % args.virtio_console,
                "-device", "virtio-serial-pci",
                "-device", "virtserialport,chardev=vcon,name=virtio9x.console"]
    if args.virtio_input:
        # the card the input driver drives; the option ROM is off for the same
        # reason it is off on the network card: nothing should try to boot it
        cmd += ["-device", "virtio-%s-pci,romfile=" % args.virtio_input]
    if args.virtio_gpu:
        # The display device, and *which* function matters: `vga` is
        # virtio-vga - one control queue plus a VGA compatibility window and a
        # video BIOS, so the machine has a console for 98's own VGA driver and
        # the same device is the scanout our VxD takes over.  `-vga none`
        # leaves it as the machine's *only* display, which is what makes the
        # QMP screendump show exactly what our driver put on scanout 0 (with a
        # second console there would be two pictures to choose between and no
        # display in the guest to say which).  `pci` is the plain
        # virtio-gpu-pci function, for a guest expected to have no VGA at all;
        # `gl` is the 3D-capable device (virtio-gpu-gl-pci) - it only comes up
        # on a host with a GL implementation, which is why the rig reports the
        # failure rather than pretending.
        what = args.virtio_gpu
        if what == "vga":
            cmd += ["-vga", "none", "-device", "virtio-vga"]
        elif what == "pci":
            cmd += ["-device", "virtio-gpu-pci"]
        elif what == "gl-pci":
            cmd += ["-display", "egl-headless", "-device", "virtio-gpu-gl-pci"]
        else:                       # gl-vga: the 3D device with a VGA window
            cmd += ["-vga", "none", "-display", "egl-headless",
                    "-device", "virtio-vga-gl"]
    if args.virtio_9p:
        # A host directory as a 9P share: the same `-virtfs` the DOS rig uses,
        # so a 9x driver attaches to the same mount tag over the same protocol
        # (the device 98 sees is the transitional 1af4:1009, which has the
        # 0.9.5 window in BAR0 *and* the 1.0 capability set).
        share = args.virtio_9p
        if share == "1":
            share = make_share_dir()
        os.makedirs(share, exist_ok=True)
        if args.virtio_9p_modern:
            # the modern-only function (no legacy I/O BAR): the same client,
            # over the virtio 1.0 transport
            cmd += ["-fsdev", "local,id=fs9,path=%s,security_model=none" % share,
                    "-device",
                    "virtio-9p-pci-non-transitional,fsdev=fs9,mount_tag=host0"]
        else:
            cmd += ["-virtfs",
                    "local,path=%s,mount_tag=host0,security_model=none" % share]
    for extra in args.extra or []:
        cmd += extra.split()
    # A virtio disk may *not* be attached at boot: SeaBIOS boots every hard
    # disk it finds, and its attempt at this one hangs before the boot sector
    # is ever reached ("Booting from Hard Disk..." and then nothing, the CPU
    # spinning in SeaBIOS).  So the disk is attached to QEMU as an unattached
    # drive and the controller and the disk are added over QMP once the
    # firmware is done - the same thing the DOS rig does with virtio-blk.
    for i, path in enumerate(args.hotplug_scsi or []):
        if not os.path.exists(path):
            make_scsi_disk(path)
        cmd += ["-drive", "id=vh%02d,file=%s,format=raw,if=none" % (i, path)]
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
    # QEMU can refuse to start - most often "Failed to get write lock" because
    # another VM still holds the disk image - and a rig that reports success for
    # a machine that never ran makes a driver look like it did nothing (the COM1
    # log of the *previous* boot is then what a test reads).  So the process is
    # checked once it has had a moment to die.
    time.sleep(3)
    if p.poll() is not None:
        print("[win9x_deploy] QEMU exited immediately (rc=%s); tail of %s:"
              % (p.returncode, os.path.join(BUILD, "win9x-qemu.log")))
        try:
            with open(os.path.join(BUILD, "win9x-qemu.log"), "r",
                      errors="replace") as f:
                for line in f.read().splitlines()[-6:]:
                    print("    " + line)
        except OSError:
            pass
        return 1
    for i, _ in enumerate(args.hotplug_scsi or []):
        time.sleep(args.hotplug_delay)
        print("[win9x_deploy] hot-plugging the virtio-scsi controller + disk")
        print(qmp('{"execute":"device_add","arguments":{"driver":'
                  '"virtio-scsi-pci","id":"vsh%02d"}}' % i))
        time.sleep(2)
        print(qmp('{"execute":"device_add","arguments":{"driver":'
                  '"scsi-hd","drive":"vh%02d","id":"vhd%02d"}}' % (i, i)))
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
            txt = "".join(chr(c) if 32 <= c < 127 else "." for c in ctx)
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
    ap.add_argument("--install-net", metavar="SYS",
                    help="copy a 9x NDIS miniport to WINDOWS/SYSTEM and queue "
                         "its Net class registry import")
    ap.add_argument("--install-net-file", metavar="SYS",
                    help="like --install-net but only the file (no registry "
                         "node): the first step of the bisection below")
    ap.add_argument("--net-no-enum", action="store_true",
                    help="with --install-net: write the class node but not "
                         "the Enum entry")
    ap.add_argument("--instance", default=INSTANCE,
                    help="the Services\\Class\\SCSI instance number (default 0000)")
    ap.add_argument("--start", action="store_true")
    ap.add_argument("--virtio-scsi", action="append", metavar="IMG",
                    help="attach a virtio-scsi controller and this disk (a "
                         "missing image is built: MBR + FAT16 + HELLO.TXT)")
    ap.add_argument("--virtio-net", action="store_true",
                    help="attach a virtio-net card on QEMU's user-mode "
                         "network (10.0.2.x), option ROM disabled")
    ap.add_argument("--virtio-console", metavar="SOCK",
                    help="attach a virtio-serial controller whose first port "
                         "is a unix socket at SOCK (tests/vcon_peer.py is the "
                         "host end of that console)")
    ap.add_argument("--virtio-input", choices=["mouse", "keyboard", "tablet"],
                    help="attach that virtio-input device")
    ap.add_argument("--virtio-gpu",
                    choices=["vga", "pci", "gl-vga", "gl-pci"],
                    help="attach the display device: vga = virtio-vga as the "
                         "machine's only console (the screendump is then our "
                         "driver's scanout), pci = plain virtio-gpu-pci, "
                         "gl-* = the 3D-capable functions")
    ap.add_argument("--virtio-9p", metavar="DIR",
                    help="share this host directory over virtio-9p "
                         "(mount_tag=host0); DIR may be `1` for a generated "
                         "test share")
    ap.add_argument("--virtio-9p-modern", action="store_true",
                    help="with --virtio-9p: use the modern-only function "
                         "(virtio-9p-pci-non-transitional, no legacy I/O BAR)")
    ap.add_argument("--virtio-9p-mkdir", action="store_true",
                    help="(re)build the test share directory under build/ "
                         "before a run - the same tree tests/run_all.sh gives "
                         "the DOS tests")
    ap.add_argument("--input-event", action="append", metavar="SPEC",
                    help="push one input event (abs:x=100, btn:left=1, "
                         "key:a=1, rel:y=-1)")
    ap.add_argument("--make-disk", metavar="IMG",
                    help="just build that test disk")
    ap.add_argument("--keys", action="append", metavar="COMBO",
                    help="send a keystroke or chord to the guest (e.g. "
                         "--keys esc --keys ctrl+esc --keys u --keys ret)")
    ap.add_argument("--hive-check", metavar="WHEN",
                    help="summarise what the guest registry says about the "
                         "driver (VM stopped): class node, MatchingDeviceId, "
                         "Enum entry")
    ap.add_argument("--system-ini-device", metavar="VXD",
                    help="add device=<VXD> to [386Enh] of the guest's "
                         "WINDOWS/SYSTEM.INI (the 3.1/95 way; see the note in "
                         "--services-vxd)")
    ap.add_argument("--vxd-deploy", action="append", metavar="NAME:FILE",
                    help="the whole static VxD install in one step: NAME:FILE "
                         "for the registry, with --vxd-deploy-file as the file"
                         " (may be repeated)")
    ap.add_argument("--vxd-deploy-file", metavar="SYS",
                    help="the .VXD to copy for --vxd-deploy")
    ap.add_argument("--vxd-deploy-ini", action="store_true",
                    help="with --vxd-deploy: also write the classic [386Enh] "
                         "device= line.  Off by default: 98 loads a VxD "
                         "named in both places *twice*, which is what made "
                         "the input and console tests report no events / no "
                         "PING answer")
    ap.add_argument("--vxd-file", action="append", metavar="LOCAL:DEST",
                    help="copy a file (a .VXD, typically) without registering "
                         "it; pair with --services-vxd")
    ap.add_argument("--system-ini-interface", action="append", metavar="VXD",
                    help="register a VxD in SYSTEM.INI [386Enh] only - the "
                         "other arm of the load experiment")
    ap.add_argument("--system-ini-reset", action="store_true",
                    help="drop the device= lines an earlier run added to "
                         "[386Enh] (TST*/VSCON*/VINPUT*)")
    ap.add_argument("--boot-log", choices=["on", "off"],
                    help="set BootLog in the guest's MSDOS.SYS (a fresh "
                         "BOOTLOG.TXT then lists every VxD it loaded)")
    ap.add_argument("--services-vxd", action="append", metavar="NAME:FILE",
                    help="register a static VxD in the registry the way 98 "
                         "loads them (Services\\VxD\\NAME with "
                         "StaticVxD=FILE); needs a boot to be imported. "
                         "Repeat it to register a whole set in one boot")
    ap.add_argument("--geometry", action="store_true",
                    help="check the installed volume's BPB geometry "
                         "(16x63, what QEMU's BIOS reports)")
    ap.add_argument("--fix-geometry", action="store_true",
                    help="with --geometry: correct it in place (the FAT does "
                         "not depend on the geometry, but 98's boot sector "
                         "stops at 'Disk I/O error' when it disagrees)")
    ap.add_argument("--hotplug-scsi", action="append", metavar="IMG",
                    help="attach this disk as a virtio-scsi controller + disk "
                         "*after* the firmware has booted (SeaBIOS hangs trying "
                         "to boot a virtio disk attached at start-up)")
    ap.add_argument("--hotplug-delay", type=int, default=8,
                    help="seconds to wait before the hot-plug (default 8)")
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
    if args.virtio_9p_mkdir:
        make_share_dir(clean=True)
        return 0
    if args.input_event:
        return input_event(args)
    if args.keys:
        for combo in args.keys:
            print("[win9x_deploy] keys %s -> %s" % (combo, send_keys(combo.split('+'))))
            time.sleep(2)
        return 0
    if args.hive_check:
        return hive_check(args.hive_check)
    if args.system_ini_device:
        return system_ini_device(args.system_ini_device)
    # a single run may do several of these (``--boot-log on`` plus a whole set
    # of --services-vxd entries, which is what the load experiments want), so
    # boot_log does not return when there is VxD work behind it
    vxd_work = bool(args.services_vxd or args.vxd_deploy or args.vxd_file
                    or args.system_ini_interface)
    if args.boot_log:
        boot_log(args.boot_log == "on")
        if not vxd_work:
            return 0
    if vxd_work:
        return vxd_deploy(args)
    if args.geometry or args.fix_geometry:
        return geometry(fix=args.fix_geometry)
    if args.stop:
        return stop(args)
    if args.install:
        return install(args)
    if args.install_net or args.install_net_file:
        return install_net(args)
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
