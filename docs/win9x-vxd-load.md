# Why 9x loads none of this pack's VxDs (solved 2026-12-23: DDB_Prev is a value, not a string)

> **Resolved 2026-12-23.**  The loader refuses a VxD whose `DDB_Prev` field is
> not the dword `0x50726576` - `'Prev'` as MSVC packs a multi-character
> constant.  This tree wrote the ASCII bytes `'P','r','e','v'` in file order
> (the dword `0x76657250`), which is what a Windows 3.0 beta-DDK VxD looks
> like, so every file built here was refused with *"built with an old beta
> version of Windows DDK"*.  With the value written correctly
> (`tools/vxdpost.py`), `build/minivxd2.vxd` loads through the SYSTEM.INI
> `device=` line and prints its `SYS_DEVICE_INIT` line on COM1, and the machine
> goes on to the desktop.  The answer is in "The answer" below; everything
> after that is the road that led to it and is kept because the measurements
> are still true.

The three Windows 9x VxDs (`vscon9x.vxd`, `vinput9x.vxd`, `vrng9x.vxd`) did
not run on the test machine until this was fixed.  Every earlier round ended in
the same place: the file was in `WINDOWS\SYSTEM`, the registry key was in the
hive, the machine booted - and COM1 stayed empty.  This page is the measurement
that produced the *diagnostic* (the loader's own message on the text screen),
the two real bugs found on the way, and finally the predicate itself.

## The answer

**How the message was found.**  `VMM32.VXD` on this machine is a Win98 *bundle*:
`MZ` header (a ~64K real-mode/unreal-mode loader in the header area) whose
`e_lfanew` (0x10000) points at a `W4` bundle directory.  The string *"with an
old beta version of Windows DDK"* is at file offset 0xDD58 - in the loader's
message block (strings run 0xC734..0xDF0D, `$`-terminated, DOS `INT 21h/9`
style, then `MPAD` padding).  The one routine that prints from that block is at
file 0x4E0E:

        push ds / push bx
        mov  ax, 0x922
        mov  ds, ax                  ; the loader's data segment
        mov  bx, dx                  ; message index
        add  bx, bx
        mov  dx, 0x3314
        add  dx, [bx+0x32C6]         ; 16-bit offset table, file 0xC6E6
        mov  ah, 9 / int 21h

Table index 31 is our message (`0x1624 + 0x3314`), and `mov dx, 0x1F; call
0x4E0E` occurs **once** in the loader: file offset 0x3650.  Everything that
reaches it arrives through one `jc` from one checker:

        0000366C  cmp byte [es:0x1AB1], 0
                  jz  ok
        00003674  mov ax, [es:0x1AB2]
                  cmp [es:0x1ABA], ax          ; is this the file we are loading?
                  jnz ok
        0000367F  mov eax, [es:0x1ABE]         ; the DDB's file offset
                  lea eax, [eax+0x3C]          ; ... + offsetof(DDB_Prev)
                  sub eax, [es:0x1A9D]         ; relative to the current image
                  cmp [si+0x28], eax ; jna ok   ; (bounds check)
        00003695  add bx, ax                   ; bx = loaded image base
        00003698  cmp dword [bx], 0x50726576
                  jnz fail (stc)               ; -> message 31, driver not loaded

So the predicate is a single dword: **`DDB_Prev` (DDB + 0x3C) must equal
0x50726576**.  That constant is `'Prev'` - but as MSVC packs a multi-character
constant (first character in the most significant byte), so the *bytes* in a
Microsoft VxD are `76 65 72 50`, not `50 72 65 76`.  Measured on the in-box
files (`tools/vxdpatch.py --list`):

        FILESEC.VXD   prev 0x50726576   rsv 0x52737631 0x52737632 0x52737633
        VFD.VXD       prev 0x50726576   rsv 0x52737631 0x52737632 0x52737633

and this tree's files had the byte order reversed (`prev 0x76657250`), because
`tools/vxdpost.py` wrote `b"Prev"`/`b"Rsv1"..` as ASCII with`d[o:o+4] = val`,
and `tools/vxdpatch.py` encoded the same assumption in its `_lit()`/`DDB_INIT`
(its report even said *"differs from MS's own 98 VxDs: 'Prev' literal"* about
the **in-box** files - the warning was right, the polarity was not).  The
message text sent four earlier rounds looking for a DDK version; the SDK
version, target version, object flags, stub, entry table and all the rest were
never the subject.

**The fix** is in `tools/vxdpost.py` (and `tools/vxdpatch.py`): the four DDB
initialiser dwords are written as values - `DDB_Prev = 0x50726576`,
`DDB_Size = 0x50`, `DDB_Reserved1..3 = 0x52737631..33` - not as ASCII.
`tools/vxdpost.py --verify` now fails a file that has the byte order wrong.

**Verified on the machine (2026-12-23 17:08):** `build/minivxd2.vxd` (the 4.6 KB
minimal VxD: a DDB, the control trampoline, one COM1 line) deployed to
`WINDOWS\SYSTEM` and named by `[386Enh] device=MINIVXD2.VXD` in SYSTEM.INI
loads and prints

        MINIVXD2: SYS_DEVICE_INIT - a wlink-built VxD ran

on COM1, no loader message, and the boot continues to the desktop.

**One rig note from the same session:** the diagnostic screenshots of the
previous round were showing `C:\WINDOWS\system\STUBMS.VXD` - a leftover
`device=` line from the MZ-stub experiment, sitting first in `[386Enh]`.  The
loader stops at the first refusal (`Press a key to continue`), so nothing after
that line was being tested in those boots.  `tests/win9x_deploy.py
--system-ini-reset` now drops those stale lines (stubms/sdk0/filesec/minivxd/
...), and the base image itself is clean.


## How to make Windows 9x say what it thinks

Three things had to be true before the machine would tell us anything.

**1. A VxD has to be named in the right place.**  Windows 98 keeps its static
VxD list in the registry (`HKLM\System\CurrentControlSet\Services\VxD\<name>`
with a `StaticVxD` value) and loads those during the real-mode phase - the
`BOOTLOG.TXT` lines `Loading Vxd = ...` name exactly the `StaticVxD` strings.
`SYSTEM.INI`'s `[386Enh] device=` lines still work *as well* (`device=FILESEC.VXD`
loads `FILESEC.VXD` on this machine), and they are the arm to experiment with:
one boot, no registry import, and **the real-mode loader prints its complaint
on the text screen** before Windows starts - which no headless run had ever
looked at.

**2. BOOTLOG.TXT has to be a fresh log.**  `--boot-log on` in
`tests/win9x_deploy.py` used to append `BootLog=1` to the *end* of `MSDOS.SYS`,
after the padding comment block - outside `[Options]`, where 98 ignores it.  So
the file never changed: three boots in a row produced byte-identical logs, and
the conclusion "BOOTLOG does not mention our VxD" was read off a leftover.  It
now inserts the switch inside `[Options]` (as `[Options]`'s first line) and
`build/BOOTLOG.TXT` is rewritten by every boot.

**3. The screen has to be looked at.**  `tests/win9x_deploy.py --shot` over QMP
plus `-snapshot` on the QEMU command line makes a diagnostic boot cheap and
safe: the disk is not written, a hard kill does not dirty the FAT, and the
loader's message is one PNG away.  This is the loop the experiments below ran
in: deploy a file, boot for ~60 s, screenshot, kill.

## What the loader said

    A device file which may be needed to run Windows is built
    with an old beta version of Windows DDK.

    Contact the software provider for a newer version of the device file.
    C:\WINDOWS\system\PRB000K.VXD
    Press a key to continue_

That string is in `VMM32.VXD` (file offset 0xDD58): the complaint comes from
VMM's loader, not from `WININIT.EXE` (which has no such text).  It appears for
*every* file this tree builds - the console, input and entropy VxDs and every
patched variant of them - and never for an in-box VxD.

## Two real bugs, found on the way

**The assembly was in a 16-bit object.**  `nasm -f obj` puts code into its
default segment `__NASMDEFSEG`, and `[bits 32]` does *not* change that
segment's attribute on disk (`use32` does).  wlink therefore emitted an LE
object with flags `0x1043` - 16-bit, non-executable, writable - and 9x's
loader only knows eight object flag combinations (measured across the 50 in-box
VxDs in this machine's `WINDOWS\SYSTEM`):

    0x2005 0x2015 0x2045 0x2023 0x1005 0xa005 0xa045 0xa055

and "a driver is invalid if even one of its objects falls outside the
descriptions in this list" (G. Chappell, *Dynamic VxD Loading*, the only
public description of VXDLDR's checks).  Every `.asm` in `win9x/` now starts
with `section _TEXT class=CODE use32`, so its text is merged into the C code's
object (flags `0x2045`).

**wlink's data object has no `shared` bit.**  A `LOCKDATA` segment becomes an
LE object with flags `0x2043` - preload, writable, 32-bit, *without* the
`shared data` bit (0x20) that every in-box data object carries (`0x2023`).
`tools/vxdpost.py --fix` (run by the build after the link, like
`tools/mpdpost.py` for the miniport) sets the bit (`0x2063`), writes the DDB
fields MS's own linker writes - `DDB_SDK_Version` = 0x040A, device version
4.10, and the `DDB_Prev`/`DDB_Size`/`DDB_Reserved1..3` initialisers `'Prev'`,
0x50, `'Rsv1'`, `'Rsv2'`, `'Rsv3'` - and the LE target Windows version 0x040A.
`tools/vxdpost.py --verify` prints all of that and is meant to be used in CI.

## What was measured, and eliminated

`tools/vxdpatch.py --list` reads an LE properly (entry table + object page map,
so the DDB is found where the loader looks, not by scanning), and the same tool
patched every candidate difference into a file that was then booted through the
`[386Enh]` arm.  Each line is one boot of the real machine:

| Changed in our VxD | Result |
|---|---|
| DDB `SDK_Version` 0x030A -> 0x040A, device 4.10, `Prev`/`Size`/`Rsv` literals | still rejected |
| LE target Windows version 0x030A -> 0x040A | still rejected |
| object flags 0x2043 -> 0x2063 (`shared data`, the in-box data type) | still rejected |
| object flags forced to 0x2045 (`preload code`, the type that holds the DDB in 48 of 49 in-box VxDs) | still rejected |
| LE entry point (0x18/0x1C) zeroed, like MS's files | still rejected |
| entry-table bundle flags byte 0x01 -> 0x03 (what MS's linker writes) | still rejected |
| first physical page padded to a 0x1000 boundary (MS's are 0x200-aligned) | still rejected |
| resource-table offset (0x50) zeroed (wlink writes the name-table offset there) | still rejected |
| `DDB_Control_Proc` set to 0 (no control procedure at all) | still rejected |
| DDB moved into the *first* object (the code object) | still rejected |
| VxD ID set to a non-zero value (the LE word at 0xC0 + `DDB_Req_Device_Number`) | still rejected |
| the whole MZ header + DOS stub replaced by MS's own (wlink's says "This is a Windows VxD dynamic link library", MS's "This program cannot be run in DOS mode", and the `e_cblp`/`e_cp` words differ) | still rejected |
| `DDB_SDK_Version` set to 0x040A, 0x0400, 0x0301 and 0x030A in four copies, one boot | same message for all four |

and the same differences were patched *into* a known-good in-box file, which
kept loading:

| Changed in `FILESEC.VXD` | Result |
|---|---|
| `DDB_SDK_Version` -> 0x030A, `DDB_Init_Order` -> 0xE0 | loads |
| `DDB_SDK_Version` -> 0x0400 | loads |
| LE target Windows version -> 0x030A | loads |
| LE fields 0x84/0x88/0x8C/0xB8/0xBC zeroed | loads |
| entry-table bundle flags byte -> 0x01 | loads |
| VxD ID changed | loads |

(One artefact worth knowing: two VxDs with the same VxD ID make the loader say
`Duplicated device: C:\WINDOWS\system\X.VXD` and skip the second - which is how
that experiment spoiled itself once.)

## After the loader: the VMM service calls that a working VxD needs

The first VxD that loaded immediately found the next layer: the calls it makes
into VMM, which had never been exercised either.  Three mistakes, each with its
own diagnostic:

* **The `int 20h` service word is ONE dword: `(device id << 16) | service`.**
  The DDK's own `VxDCall` macro (C header `INC_WIN98_VMM.H`, MASM
  `INC_WIN98_VMM.INC` → `GenDD`) emits `int 20h` followed by
  `@@&P`, and `@@&Procedure = (Device_ID SHL 16) + Num_Services`.
  `win9x/common/vmmsvc.asm` wrote the service number and the device id as two
  separate dwords, so VMM saw `(device 0, service n)` - device 0 being the
  caller - and printed

      Invalid VxD dynamic link call from VINPUT9X(01) + 00001BA8 to device
      "VINPUT9X", service 53.

  (0x53 is `_PageAllocate` in VMM's service table.)  The offsets in that
  message are the caller's return address, which put the failing call in
  `vxd_page_alloc`.

* **The CDecl services are entered as C functions - the DDK wrapper is
  `VxDJmp`.**  `BASE/VXDWRAPS/VMM/VMM2BZ.ASM` in the Windows 95 DDK is the
  whole wrapper:

      MakeCDecl _PageAllocate        ; = StartCDecl _PageAllocate
                                     ;       VxDJmp _PageAllocate
                                     ;   EndCDecl

  `VxDJmp` sets bit 15 of the service word (`DL_Jmp_Mask` 0x8000): VMM drops
  the `int 20h` return address and jumps to the service, which therefore sees
  `[esp] = return`, `[esp+4] = arg1`, ... exactly like a C call.  The same is
  true of `_PageFree` (VMM2DZ.ASM) and `_MapPhysToLinear` (VMM01Z.ASM).  The
  other two services this pack uses are *not* CDecl - `Set_Global_Time_Out`
  and `Cancel_Time_Out` are register wrappers (`VMM15Z.ASM`, `VMM16Z.ASM`:
  pfnTimeout→ESI, cms→EAX, refData→EDX, handle back in ESI) and stay as they
  were.  `vmmsvc.asm` now pushes the arguments, puts a trampoline address where
  the service's `ret` will go, and calls with the jump bit set.

* **`_PageAllocate`'s second argument is a page type, not a flag word.**  The
  VMM.INC tables (Windows 95 DDK `INC32/VMM.INC`) are

      pType:  PG_VM 0, PG_SYS 1, PG_PRIVATE 3, ...
      flags (arg 8): PAGEZEROINIT 0x01, PAGEUSEALIGN 0x02, PAGECONTIG 0x04,
                     PAGEFIXED 0x08, ..., PAGELOCKED 0x80

  and the DDK's own sample call is `_PageAllocate(1, PG_SYS, 0, 0, 0, -1, 0,
  PageLocked)` (EATPAGES.ASM).  `vxd9x.h` had "contig 1, fixed 0x10, zeroinit
  0x80" - none of the three - and passed that as the page type, so every
  allocation failed and the driver reported "no contiguous page locked
  memory".

Two more things a VxD has to know about the memory it gets, both measured on
the machine:

* **the linear address is not the physical one**, and ring 0 does *not* see all
  of physical memory linearly: the modern virtio windows have to be mapped
  with `_MapPhysToLinear` before they can be touched (writing to the BAR
  address directly killed the machine).  `v32_map_phys` is the hook in the
  shared core; the VxD driver installs it before `v32_scan()`;
* `_PageAllocate` returned a linear address (0xCB5A7000 ...) but wrote nothing
  back through the `PhysAddr` argument (the 7th), so the drivers take the
  linear address as the physical one; that the device really reads the rings
  at those addresses is what the input-event test then shows.

## The open question (answered above: the DDB_Prev value)

**The message is not a version check.**  Four copies of the minimal VxD with
`DDB_SDK_Version` set to 0x040A, 0x0400, 0x0301 and 0x030A were booted in one
go; the loader said the identical sentence for all four.  So it is not reading
that field (and probably not our DDB at all) - the wording is a generic "I will
not take this file" complaint, and it is worth saying so because the text sent
three earlier rounds looking for a DDK version to change.  (The same file also
shows the duplicate-device artefact: the four copies had to be given different
VxD IDs, or the loader stops after the first with `Duplicated device`.)

**The smallest VxD this toolchain can build is rejected too.**
`win9x/test/minivxd2.c` (`tools/build_win9x.sh minivxd`) is a DDB, the control
trampoline from `win9x/common/vxdctl.asm`, and one line of COM1 output - no
virtio code, no globals, 4.6 KB - and after `vxdpost --fix` its LE has the same
shape as an in-box file (two objects, `0x2045`/`0x2063`, SDK 0x040A, DDB in
object 2).  It is rejected with the same message.

So the subject *looked like* **wlink's VxD output as such**, not this pack's
drivers (it was not: the byte the loader reads is in the DDB, which is what a
DDB written by a different tool would have got right by accident - the
elimination list below is what narrowed it to a field, so it is kept), and the
next steps were, in that order:

1. **Find the predicate.**  The message lives in `VMM32.VXD` at file offset
   0xDD58; VMM32 is a 9x bundle rather than a plain LE, so the next move is to
   locate the code that references that string (search the code objects for
   the string's linear address) and read what it compares.  Every field a VxD's
   LE header has has now been eliminated by experiment except the ones wlink
   writes in a way MS's linker does not (the MZ stub's text and `e_cblp/e_cp`
   are the obvious remaining candidates - `tools/vxdpatch.py --list` prints
   both).
2. **Or bypass the question**: patch the LE that wlink wrote into the exact
   byte layout MS's linker produces (the differences are now enumerable: stub,
   0x94, fixup-section size, the trailing "loader" area), or assemble the LE
   with a small tool from the same objects.
3. **Or use a different producer** for the VxD image (the DDK's own tools are
   not in this tree because they are not redistributable, but the DDK is on the
   machine that built the test image).

Until one of those landed, `build/*.vxd` were "MS-shaped but unproven".  **That
is history now**: the predicate was the `DDB_Prev` value (see "The answer"
above), `tools/vxdpost.py` writes it, `build/minivxd2.vxd` loads, and three of
this pack's VxDs have since run on the machine - `vinput9x` (bring-up),
`vgpu9x` (colour bars on scanout 0) and `v9p9x` (the host directory).  Nothing
in this section should be read as the current state of the tree; the *load
question* is answered, and what is left for each driver is in `STATUS.md`.

## Rigs and tools that came out of this round

* `tests/win9x_deploy.py`
  * `--services-vxd NAME:FILE` may be repeated: one `.REG` and one StartUp
    `.BAT` for a whole set of VxDs, so one boot registers many (the load
    experiments need a matrix, not one driver per boot).
  * `--system-ini-interface VXD` names a VxD in `[386Enh]` only, and
    `--system-ini-reset` takes the lines an earlier run added back out (the
    `device=` arm of an experiment has to be reproducible).
  * `--vxd-file LOCAL:DEST` copies a file without registering it.
  * `--boot-log on` now really sets `BootLog` (see above).
* `tools/vxdpatch.py` - read an LE VxD the way the loader does (entry table ->
  object page map -> DDB), print the DDB and the load-time relocations, and
  patch individual header/DDB fields for experiments (`--zero-eip`,
  `--entry-flags`, `--vxd-id`, `--control-proc`, `--init-order`,
  `--align-pages`, `--name`, ...).
* `tools/vxdpost.py` - the post-link pass the build runs, plus `--verify` for
  CI: the object types, the DDB fields and the target Windows version.
* `tools/dumple.py` still finds the DDB by scanning for the SDK-version word;
  `tools/vxdpatch.py --list` is the authoritative reader (it uses the entry
  table and the page map), and the two agree on every file checked here.
* A diagnostic boot recipe: `--start --extra=-snapshot`, wait ~55 s, `--shot`,
  and a key press between messages (`Press a key to continue`).
