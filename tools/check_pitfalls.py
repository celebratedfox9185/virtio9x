#!/usr/bin/env python3
"""check_pitfalls.py - project specific static checks.

Every rule here exists because it caught a real bug (or would have):

  * SCSI CDB LBAs are big-endian; writing them little-endian works for LBA 0
    and fails every other sector with CHECK CONDITION 05/21.
  * A virtio-scsi read chain is request, response, data-in - the response is
    the first device-writable buffer.  Swapping that makes the device write
    the response into the data buffer.
  * Both DOS block drivers come from one source, so log lines must use the
    V9X_TAG macro, never a hard-coded "VBLK: ".
  * `-3r` is not a valid wcc16 option ('r' gets parsed as a file name).
  * The asm-facing prototypes are __cdecl and take u16/u32; `unsigned` is a
    different type to Watcom's 16-bit compiler and silently mismatches.
  * INT 21h AH=36h takes a 1-based drive number (0 = current), so a tool that
    passes its 0-based loop index asks about the wrong drive.
  * A DOS .SYS image must stay below 64K; DOS silently truncates it otherwise.
  * A 9x storage driver is a **PE** image, not an LE VxD: wlink's "format
    windows vxd" drops the DDK import records ("export and import records not
    valid for a Windows VxD dynamic link library") and the link fails.
  * On 9x the loader calls the *exported* `DriverEntry` and IOS resolves the
    SCSIPORT services by *name* from `SCSIPORT.SYS`.  A decorated entry symbol
    cannot be named in a wlink directive at all ('@' opens a response file),
    and a decorated import name is never resolved.
  * A hook that takes over a *hardware* interrupt tail-jumps the frame it was
    entered with to the previous handler; it must not `pushf` + `call far` it
    as a subroutine.  On FreeDOS the timer vector is the kernel's own IRQ
    entry, which is written to be entered by the hardware (it switches to a
    stack of its own and returns to the interrupted code itself), so a call
    into it never comes back on the frame the caller expects - the guest took
    a #DB it could not dispatch and reset.

  * A 9x storage INF declares the class 9x actually has: `SCSIAdapter`
    (REGSTR_KEY_SCSI_CLASS in the DDK), not the NT name `SCSI`.  The rig's
    node writer had this right long before the shipped INF did, which is how
    a release can install nothing at all and look like "the driver never
    loaded".

Exit code 1 if any rule fires.
"""
import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
problems = []
warnings = []


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8", errors="replace") as f:
        return f.read().split("\n")


def fail(rule, rel, line, text):
    problems.append(f"{rule}: {rel}:{line}: {text.strip()[:110]}")


def warn(rule, rel, line, text):
    warnings.append(f"{rule}: {rel}:{line}: {text.strip()[:110]}")


def files(pattern_dir, exts=(".c", ".h", ".asm", ".inc", ".py", ".sh")):
    out = []
    for base, dirs, names in os.walk(os.path.join(ROOT, pattern_dir)):
        if ".git" in base or "build" in base or "__pycache__" in base:
            continue
        for n in names:
            if n.endswith(exts):
                out.append(os.path.relpath(os.path.join(base, n), ROOT))
    return sorted(out)


# --- rule 1: CDB LBA must be big-endian ---------------------------------
for rel in files("dos") + files("win9x"):
    for i, line in enumerate(read(rel), 1):
        if re.search(r"wr32\s*\(\s*&\s*cdb\s*\[\s*2\s*\]", line):
            fail("CDB-LBA-ENDIAN", rel, i, line)
        # a little-endian byte order on cdb[2..5] is wrong for SCSI
        if re.search(r"cdb\[2\]\s*=\s*\(u8\)\s*v\b", line):
            fail("CDB-LBA-ENDIAN", rel, i, line)

# --- rule 2: scsi chain order (response before data-in) ------------------
rel = "dos/common/vscsi.c"
src = "\n".join(read(rel))
if src:
    i_resp = src.find("OWN_PHYS(&rs.resp[0])")
    i_in = src.find("SCSI_DIR_IN) {")
    if i_resp > 0 and i_in > 0 and i_resp > i_in:
        problems.append("SCSI-CHAIN-ORDER: dos/common/vscsi.c: the response "
                        "buffer must be queued before the data-in buffer")

# --- rule 2b: ... and so must the 32-bit twin ---------------------------
# The rule above only looked at the DOS file, and the 32-bit one had the
# data-in *before* the response until 2026-12-25: nothing had ever run it (the
# miniport does not load on this 98 install yet), so the two files were read
# against each other instead.  Same order, checked the same way.
rel = "win9x/common/virtio32.c"
src32 = "\n".join(read(rel))
if src32:
    i_req = src32.find("bufs[nb].addr = req_phys;")
    i_out = src32.find("if (dir == SCSI32_OUT)")
    i_resp = src32.find("bufs[nb].addr = resp_phys;")
    i_in = src32.find("if (dir == SCSI32_IN)")
    if not (0 <= i_req < i_out < i_resp < i_in):
        problems.append("SCSI-CHAIN-ORDER: %s: the chain must be request, "
                        "data-out, response, data-in (the response is the "
                        "first device-writable buffer)" % rel)

# --- rule 2c: the port driver's Length is part of the answer -------------
# ScsiPortGetPhysicalAddress() translates one address and reports how far that
# run reaches through its OUT Length; an SRB's buffer is not promised to be
# contiguous for the whole transfer.  The walk that respects that lives in one
# place (win9x/common/srb32.c) so that a new caller cannot quietly take just
# the address again.
for rel in files("win9x"):
    if rel == "win9x/common/srb32.c" or not rel.endswith(".c"):
        continue
    for i, line in enumerate(read(rel), 1):
        # a comment that *names* the call is not a call (the drivers explain
        # why they do not use it directly)
        if line.lstrip().startswith(("*", "/*", "//")):
            continue
        if re.search(r"ScsiPortGetPhysicalAddress\s*\(", line):
            fail("SRB-RUN-LENGTH", rel, i,
                 "call srb32_runs()/srb32_uncached_phys() instead: the Length "
                 "is part of the answer, and a buffer is not one run")

# --- rule 2d: no preprocessor directive inside an expression -------------
# dos/common/v9p.c used to read `len =` / `#ifdef WITH_MODERN` / `#endif` /
# `(u16)(io_inb(...) | ...)` in one assignment, and the 16-bit compiler (-
# OpenWatcom 2.0, -os) dropped the store into `len` in the legacy build: the
# two io_inb() calls stayed (for their side effects, which is what W302 said)
# and the *uninitialised* local was then used as a length - `p9_mount[len] = 0`
# wrote wherever that happened to point in the driver's data segment.  The
# warning was the only sign; the missing store showed up in wdis.  An operator
# at the end of a line is where a directive must not appear.
OP_TAIL = re.compile(r"[=?:,|&+*/<>-]\s*$")


def without_comment(line):
    """The code part of a line: a trailing /* ... */ comment is not an
    operator (and `continue; /* ... */` ends with one)."""
    return re.sub(r"/\*.*?\*/", "", line).rstrip()


for rel in files("dos") + files("win9x"):
    if not rel.endswith((".c", ".h")):
        continue
    lines = read(rel)
    for i, line in enumerate(lines):
        if not re.match(r"\s*#\s*(if|ifdef|ifndef|else|elif|endif)\b", line):
            continue
        j = i - 1
        while j >= 0 and (not lines[j].strip() or
                          lines[j].lstrip().startswith(("/*", "*", "//"))):
            j -= 1
        if j >= 0 and OP_TAIL.search(without_comment(lines[j])):
            fail("CPP-IN-EXPRESSION", rel, i + 1,
                 "a directive between an operator and its operand: the "
                 "compiler may drop the expression (see v9p.c, 2026-12-25)")

# --- rule 3: no hard-coded driver log tags -------------------------------
for rel in files("dos"):
    for i, line in enumerate(read(rel), 1):
        # VBLK/VSCSI come from one shared source and must use V9X_TAG; VNET is
        # a single-purpose driver, so its literal tag is fine
        if re.search(r'dbg_puts\(\s*"(VBLK|VSCSI):', line):
            fail("LOG-TAG", rel, i, line)

# --- rule 4: invalid wcc16 flags in the build scripts -------------------
for rel in files("tools", exts=(".sh",)) + files("tests", exts=(".sh",)):
    for i, line in enumerate(read(rel), 1):
        if re.search(r"\s-3r\b", line):
            fail("WCC16-FLAG", rel, i, line)

# --- rule 5: asm-facing prototypes are __cdecl and take u16/u32 ---------
rel = "dos/inc/v9x.h"
for i, line in enumerate(read(rel), 1):
    if "__cdecl" in line and re.search(r"\bunsigned\b", line):
        fail("ASM-PROTOTYPE", rel, i, line)

# --- rule 6: AH=36h wants 1-based drive numbers ------------------------
for rel in files("dos/tools"):
    lines = read(rel)
    for i, line in enumerate(lines):
        if "0x3600" in line:
            window = "\n".join(lines[i:i + 8])
            if "drv + 1" not in window and "drive + 1" not in window:
                fail("AH36-1BASED", rel, i + 1, line)

# --- rule 7: DOS driver images stay below 64K --------------------------
bdir = os.path.join(ROOT, "build")
if os.path.isdir(bdir):
    for n in sorted(os.listdir(bdir)):
        if n.lower().endswith(".sys"):
            sz = os.path.getsize(os.path.join(bdir, n))
            if sz >= 65536:
                problems.append(f"IMAGE-64K: build/{n} is {sz} bytes "
                                "(DOS truncates drivers at 64K)")

# --- rule 8: never vendor the closed DDK ------------------------------
try:
    tracked = subprocess.run(["git", "-C", ROOT, "ls-files"],
                             capture_output=True, text=True).stdout.split()
except OSError:
    tracked = []
for rel in tracked:
    base = os.path.basename(rel).lower()
    if base in ("miniport.h", "srb.h", "scsi.h", "scsiport.lib",
                "ndis.h", "vmm.inc", "basedef.h"):
        fail("VENDORED-DDK", rel, 0, "closed-source DDK file in the tree")

# --- rule 9: no absolute home paths in scripts/code -------------------
# The machine this pack was developed on is not the machine it runs on, so a
# script that names /home/<someone>/... only works for one user: `$HOME`, or an
# environment variable with a `$HOME` default, is the form to use.  The rule
# fires on the shape of the path, not on one developer's name (it used to match
# a single hardcoded home directory, which is why *that* home directory was
# written down in this file - see docs/repo-audit.md).
HOME_PATH = re.compile(r"/(home|Users)/[A-Za-z0-9._-]+")
for rel in files("tools") + files("tests") + files("dos") + files("win9x"):
    if rel.endswith(".md"):
        continue
    for i, line in enumerate(read(rel), 1):
        if HOME_PATH.search(line):
            warn("ABS-PATH", rel, i, line)

# --- rule 10: commit identity (warning only, CI merges may differ) -----
try:
    emails = subprocess.run(["git", "-C", ROOT, "log", "--format=%ae"],
                            capture_output=True, text=True).stdout.split()
    bad = [e for e in set(emails) if e and "celebratedfox9185" not in e]
    if bad:
        warnings.append("IDENTITY: commits authored by " + ", ".join(sorted(bad)))
except OSError:
    pass

# --- rule 11: a .mpd in build/ must be a PE, not an LE VxD ----------------
if os.path.isdir(bdir):
    for n in sorted(os.listdir(bdir)):
        if n.lower().endswith(".mpd"):
            d = open(os.path.join(bdir, n), "rb").read()
            if d[:2] != b"MZ":
                fail("MPD-NOT-PE", "build/" + n, 0, "not an MZ/PE image")
            else:
                e = struct.unpack("<I", d[0x3c:0x40])[0] if len(d) > 0x40 else 0
                if d[e:e + 4] != b"PE\0\0":
                    fail("MPD-NOT-PE", "build/" + n, 0,
                         "no PE header at 0x%x (LE = wrong format)" % e)

# --- rule 12: the miniport is not linked as a VxD -----------------------
for i, line in enumerate(read("tools/build_win9x.sh"), 1):
    if re.search(r"format\s+windows\s+vxd", line) and "vscsi9x" in line:
        fail("MPD-VXD-FORMAT", "tools/build_win9x.sh", i, line)

# --- rule 13: the miniport entry keeps its undecorated name ------------
rel = "win9x/scsi/vscsi9x.c"
src9x = "\n".join(read(rel))
if src9x and '#pragma aux DriverEntry "_*"' not in src9x:
    problems.append("MPD-ENTRY-NAME: %s: DriverEntry must keep "
                    '#pragma aux DriverEntry "_*": a __stdcall symbol is '
                    "_DriverEntry@8 and wlink directives cannot name a symbol "
                    "that contains '@'" % rel)

# --- rule 14: the import module name is corrected after the link -------
if src9x and "mpdpost.py" not in "\n".join(read("tools/build_win9x.sh")):
    problems.append("MPD-IMPORT-NAME: tools/build_win9x.sh: wlink writes the "
                    "import module as SCSIPORT.dll (it renames the DDK library "
                    "member); run tools/mpdpost.py after the link")

# --- rule 15: the installed 9x base image is never tracked -------------
# It is 700 MB of FAT with an unattended Windows 98 SE install on it - a copy of
# Windows, product key included - so it is not something to publish and not
# something a clone should ever carry: images/ is gitignored and the file is
# made locally (tests/win9x_install.py --snapshot, docs/RUNBOOK.md section 5).
try:
    tracked = subprocess.run(
        ["git", "-C", ROOT, "ls-files", "--error-unmatch",
         "images/win98se-base.img.xz"], capture_output=True, text=True).stdout
except OSError:
    tracked = ""
if tracked.strip():
    problems.append("BASE-IMAGE: images/win98se-base.img.xz must not be "
                    "tracked (images/ is gitignored): it is an installed "
                    "Windows 98 SE, not something to redistribute, and 700 MB "
                    "of FAT would live in every clone forever")

# --- rule 17: an assembly file has to say which segment it is in ---------
# An .asm file with no `segment` directive is assembled into a segment of its
# own, and the linker puts that somewhere else in the image.  Everything then
# looks fine - the symbol resolves, the call runs - until the callee returns:
# `push cs; push .ret; ...; retf` (how a C program makes a far call to a driver
# entry point) pushes the *caller's* CS with an offset that belongs to the
# helper's segment, so the return lands in nothing.  That is what happened to
# dos/tools/drvcall.asm: the tools printed one line, the driver executed the
# command, and the program died on the way back - `class=CODE` in the segment
# directive is the whole fix.
for rel in files("dos") + files("win9x"):
    if not rel.endswith(".asm"):
        continue
    text = "\n".join(read(rel))
    if "global _" not in text:
        continue
    if not re.search(r"^\s*(?:segment|section)\s+\w+.*class=", text, re.M):
        fail("ASM-SEGMENT", rel, 0,
             "an assembly file that defines symbols needs a `segment ... "
             "class=CODE` directive: without one the linker places this code "
             "in a segment of its own, and `push cs` return frames (or near "
             "calls into it) then mean the wrong thing")

# --- rule 18: a declaration of an asm helper is __cdecl ----------------
# Every asm helper in this tree is written for __cdecl (arguments on the
# stack, above the far-call frame).  A C declaration that leaves the
# convention off is a silently different call: with the 16-bit compiler's
# default it is a register call, and the helper then reads arguments that
# were never pushed.
asm_globals = set()
for rel in files("dos") + files("win9x"):
    if not rel.endswith(".asm"):
        continue
    for line in read(rel):
        m = re.match(r"\s*global\s+_([A-Za-z_]\w*)\s*$", line)
        if m:
            asm_globals.add(m.group(1))
if asm_globals:
    for rel in files("dos") + files("win9x"):
        if not rel.endswith((".c", ".h")):
            continue
        for i, line in enumerate(read(rel), 1):
            if "extern" not in line or "(" not in line:
                continue
            for sym in asm_globals:
                if re.search(r"\b%s\s*\(" % re.escape(sym), line) and \
                        "__cdecl" not in line:
                    fail("ASM-CDECL", rel, i,
                         "a declaration of the asm helper `%s` without "
                         "__cdecl: the helper takes its arguments on the "
                         "stack" % sym)

# --- rule 16: a saved interrupt vector is tail-jumped, never called ------
# `call far [cs:_up_target]` in dos/net/vnet_hdr.asm is *not* this: that is the
# packet driver upcalling its client, which by contract ends in a RETF.  What
# this rule is about is a saved *interrupt vector* (a name with `old` in it),
# which - for a hardware interrupt on FreeDOS - is not a returnable subroutine.
for rel in files("dos") + files("win9x"):
    if not rel.endswith(".asm"):
        continue
    for i, line in enumerate(read(rel), 1):
        if re.search(r"^\s*call\s+far\s+\[cs:_\w*old", line):
            fail("IRQ-CHAIN-CALL", rel, i, line)

# --- rule 19: a 9x storage INF declares the class 9x has ----------------
# The class 9x resolves a SCSI port driver under is `SCSIAdapter` - the DDK
# says so itself (REGSTR_KEY_SCSI_CLASS in INC_WIN98_REGSTR.H) and every
# storage INF Microsoft shipped on the 98 SE CD declares it (advansys/asc3550,
# qlogic/ql400, tekram/trm390, compaq/oemsetup, ...).  `SCSI` is the NT name,
# and an INF that offers it puts the device node in a class 9x has no handler
# for: the install does nothing, or the installer goes looking for a class
# installer that does not exist and faults.  Not hypothetical - the first
# release shipped Class=SCSI in both storage INFs while the rig's own node
# writer (tests/win9x_deploy.py, CLASS = "SCSIAdapter") already had it right.
for rel in ("win9x/scsi/vscsi9x.inf", "win9x/blk/vblk9x.inf"):
    for i, line in enumerate(read(rel), 1):
        m = re.match(r"\s*Class\s*=\s*(\S+)", line, re.I)
        if m and m.group(1).strip().lower() != "scsiadapter":
            fail("INF-SCSI-CLASS", rel, i,
                 "Class=%s - 9x's SCSI class is SCSIAdapter" % m.group(1))

# --- rule 19b: ... and it names the port driver the way 9x does ----------
# A 9x storage node is two values: DevLoader=*IOS (IOS is the loader) and
# PortDriver=<the .MPD> (the file IOS loads - AdvanSys writes `PortDriver`,
# Compaq's setup disk writes `PortDriver`, so does ours).  A missing pair
# installs a file nothing ever loads, which is exactly what "the driver is
# there but IOS never starts it" looks like on the guest.
for rel in ("win9x/scsi/vscsi9x.inf", "win9x/blk/vblk9x.inf"):
    text = "\n".join(read(rel))
    if not re.search(r"DevLoader\s*,\s*,\s*\*IOS", text, re.I):
        fail("INF-DEVLOADER", rel, 0, "no `DevLoader,,*IOS` value")
    if not re.search(r"PortDriver\s*,\s*,\s*\S+\.MPD", text, re.I):
        fail("INF-PORTDRIVER", rel, 0,
             "no `PortDriver,,<file>.MPD` value")

# --- rule 20: the setup disk and the driver INFs agree ------------------
# OEMSETUP.INF is what 98's *setup* reads off a driver disk (the only name it
# looks for); VSCSI9X.INF and VBLK9X.INF are what Add New Hardware and Device
# Manager read once 98 is up.  They describe the same two devices, so if their
# hardware ids drift apart, setup offers a driver for a device that is not
# there - and the install that needs it most is the one onto the disk setup
# itself is booting from.
def hw_ids(text):
    return set(re.findall(
        r"PCI\\VEN_[0-9A-Fa-f]{4}&DEV_[0-9A-Fa-f]{4}(?:&SUBSYS_[0-9A-Fa-f]{8})?",
        text))


oem = "win9x/oemsetup/oemsetup.inf"
oem_text = "\n".join(read(oem))
if not re.search(r'Signature\s*=\s*"\$Windows 95\$"', oem_text, re.I):
    fail("INF-OEMSETUP-SIG", oem, 0,
         'a setup driver disk says Signature="$Windows 95$"')
m = re.search(r"(?mi)^\s*Class\s*=\s*(\S+)", oem_text)
if not m or m.group(1).strip().lower() != "scsiadapter":
    fail("INF-OEMSETUP-CLASS", oem, 0,
         "Class=%s - 9x's SCSI class is SCSIAdapter" % (m.group(1) if m else "?"))
if not re.search(r"DevLoader\s*,\s*,\s*\*IOS", oem_text, re.I):
    fail("INF-OEMSETUP-IOS", oem, 0, "no `DevLoader,,*IOS` value")
oem_ids = hw_ids(oem_text)
if not oem_ids:
    fail("INF-OEMSETUP-IDS", oem, 0, "no hardware ids in the models section")
for rel, devs in (("win9x/scsi/vscsi9x.inf", ("DEV_1004", "DEV_1048")),
                  ("win9x/blk/vblk9x.inf", ("DEV_1001", "DEV_1042"))):
    def in_family(ids):
        return {i for i in ids if any(d in i.upper() for d in devs)}

    driver_ids = in_family(hw_ids("\n".join(read(rel))))
    disk_ids = in_family(oem_ids)
    missing = driver_ids - disk_ids
    extra = disk_ids - driver_ids
    if missing:
        fail("INF-OEMSETUP-IDS", oem, 0,
             "%s offers %s and the setup disk does not"
             % (rel, ", ".join(sorted(missing))))
    if extra:
        fail("INF-OEMSETUP-IDS", oem, 0,
             "the setup disk offers %s, which %s does not"
             % (", ".join(sorted(extra)), rel))

# --- rule 21: both virtio transports are claimed ------------------------
# A virtio function is either *transitional* (1af4:100x, the 0.9.5 I/O window
# plus the modern capability windows) or *modern-only* (1af4:104x, capability
# windows and no I/O BAR at all) - QEMU picks by disable-legacy, and a function
# behind a PCIe port defaults to modern-only, which is what Proxmox hands a
# guest.  The 9x transport in win9x/common/virtio32.c drives either window
# (v->modern), so a driver that lists only the legacy id is simply not offered
# a driver on half the machines it runs on - and the one machine that needs it
# most is a fresh install whose disk is on a modern-only controller.  Both id
# sets belong in the INF, for every driver that has one.
for rel, legacy, modern in (("win9x/scsi/vscsi9x.inf", "DEV_1004", "DEV_1048"),
                            ("win9x/blk/vblk9x.inf", "DEV_1001", "DEV_1042"),
                            ("win9x/net/vnet9x.inf", "DEV_1000", "DEV_1041")):
    ids = hw_ids("\n".join(read(rel)))
    has_legacy = any(legacy in i.upper() for i in ids)
    has_modern = any(modern in i.upper() for i in ids)
    if has_legacy != has_modern:
        fail("INF-MODERN", rel, 0,
             "claims %s but not %s (or the other way round): the driver drives "
             "both transports" % (legacy, modern))

for w in warnings:
    print("warning: " + w)
for p in problems:
    print("error:   " + p)
print(f"check_pitfalls: {len(problems)} error(s), {len(warnings)} warning(s)")
sys.exit(1 if problems else 0)
