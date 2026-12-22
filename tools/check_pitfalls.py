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

Exit code 1 if any rule fires.
"""
import os
import re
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
for rel in files("tools") + files("tests") + files("dos") + files("win9x"):
    if rel.endswith(".md"):
        continue
    for i, line in enumerate(read(rel), 1):
        if "$HOME" in line and "getenv" not in line and "environ" not in line:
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

for w in warnings:
    print("warning: " + w)
for p in problems:
    print("error:   " + p)
print(f"check_pitfalls: {len(problems)} error(s), {len(warnings)} warning(s)")
sys.exit(1 if problems else 0)
