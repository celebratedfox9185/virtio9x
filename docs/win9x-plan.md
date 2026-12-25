# Windows 9x: where the drivers stand, and what the next step is

> **Read this first (added 2026-12-25).**  This page is the 9x side's working
> log: it was written round by round, and several of its "next steps" are now
> done - the VxD loader (2026-12-23, `DDB_Prev`), the NDIS miniport load
> (2026-12-23), the storage node's class name, and `vrng9x.vxd`'s silent
> control procedure.  The *interfaces* it documents (what a 9x storage driver
> is, the INF values, the registry vocabulary, `MatchingDeviceId`, why a virtio
> disk must not be attached at boot) are the load-bearing part and are still
> accurate.  For the current state per driver read `README.md`'s table and
> `STATUS.md`; for what is left on 9x it is one thing, not five: **the machine
> enumerates no PCI function**, so nothing binds (`docs/dos-9p.md` §8 and
> `docs/ROADMAP.md` tier 0 have the routes).

## What builds today

* `win9x/common/virtio32.c` - the 32-bit (flat, ring-0) virtio core: PCI
  access, legacy handshake, split virtqueues, and the blk / scsi / rng front
  ends.  Compiles with `wcc386 -bt=nt` against the real 98 DDK headers.
* `win9x/common/io32.asm` - the port I/O helpers, as real functions with the
  DDK's calling convention (see below).
* `win9x/scsi/vscsi9x.c` - the SCSIPORT miniport.  **Compiles and links**
  against the 98 DDK into `build/vscsi9x.mpd` (see the recipe below).
* `win9x/scsi/vscsi9x.inf` - the installation file (see the install section).
* `tests/win9x_check.sh` - the build plus a check of the image that came out;
  it runs in CI without the closed DDK (stub link), see
  `tests/win9x_scsiport_stubs.asm`.

## The SRB's data buffer is not one run (2026-12-25)

The two storage miniports used to translate the SRB's data buffer with one
call and hand the device the whole transfer length from it:

    phys = ScsiPortGetPhysicalAddress(DeviceExtension, Srb,
                                      Srb->DataBuffer, &len).LowPart;
    v32_scsi_cmd(v, target, 0, cdb, cdblen, phys, Srb->DataTransferLength, ...);

`len` - the number of bytes that are *contiguous with the returned address*,
which is what the DDK's OUT parameter is for - was thrown away.  An SRB's data
buffer is not promised to be contiguous for `DataTransferLength` (the port
driver hands over whatever the I/O system's buffer looks like), so whenever it
is not, the device was told to write past the end of the run it was given, into
whatever physical memory follows.  Silent corruption, invisible to a polled
miniport that registers no interrupt.

The fix uses the shape virtio already has: the buffer is walked run by run and
the device gets **one descriptor per run in one chain** - no bounce buffer, no
copy, and the device's own scatter/gather does the rest:

    win9x/common/srb32.c   srb32_runs()             the walk (and the only
                                                     caller of ScsiPortGet-
                                                     PhysicalAddress() left -
                                                     the linter enforces it)
                           srb32_uncached_phys()    the same check for the
                                                     uncached extension, whose
                                                     page-alignment arithmetic
                                                     only works if the whole
                                                     block is one run
    win9x/common/virtio32.c v32_scsi_cmd_sg()        request, data-out,
                            v32_blk_rw_sg()          response, data-in - one
                                                     descriptor per run

The chain limit is `V32_MAX_CHAIN` (40) rather than the hard 8 it used to be:
a 64 KB transfer whose 4 KB pages are all separate is 17 runs, plus the request
and the response.  A buffer needing more runs than `SRB32_MAX_RUNS` (34) is
refused with a log line rather than sent as a chain that does not cover it -
and it cannot be split around the problem, because a run boundary is not sector
aligned and a read's CDB has to stay sector aligned.  `vblk9x.c` walks each
64 KB chunk of its transfer separately for the same reason (a chunk boundary
*is* sector aligned).

The same review found the 32-bit virtio-scsi chain had the data *before* the
response in both directions, which is wrong for a read - spec 5.6.6.1 and
`dos/common/vscsi.c`'s own comment both say the response is the first
device-writable buffer, and `tools/check_pitfalls.py` rule 2 exists because
getting it wrong makes the device write the response into the data.  Rule 2
only looked at the DOS file; rule 2b checks the 32-bit one now, and the chain
order is the same in both.

**Not verified on the machine**: the miniports do not load on this 98 install
yet (the section below), so this is compile- and link-verified against the real
DDK plus review.  What a machine run would show is the once-only log line
`VSCSI9X: the SRB buffer is not one run, using a scatter list` - if it never
appears, the fast path (one run, unchanged behaviour) is what every request
took.

## A 9x storage driver is a PE image, not a VxD

This is the finding that unblocked the link, and it is worth stating plainly
because the previous round had it backwards:

**`IDENT9X.MPD`** - the 9x build of RDC's IDENT, a SCSI miniport of exactly the
kind we are writing - is **not** an LE VxD.  `tools/dumppe.py` on it says:

    machine 0x14c  subsystem 1 (native)  image base 0x10000  entry 0x4c9c
    exports : DriverEntry
    imports from SCSIPORT.SYS:
        ScsiPortGetPhysicalAddress ... ScsiPortInitialize ... ScsiPortNotification

A PE32 with the *native* subsystem, one exported `DriverEntry`, and its
imports resolved **by name** - undecorated names (`ScsiPortInitialize`, not
`_ScsiPortInitialize@16`) - from `SCSIPORT.SYS`.  That is why the DDK ships
`scsiport.lib` as a Microsoft COFF import library and why IDENT's linker
response file reads `-submachine:i386 -subsystem:native,4.00 -entry:DriverEntry
-export:DriverEntry`: that is a PE link, and MS LINK's own `/VXD` is not
involved at all.

So "the link blocker" of the previous round - *Microsoft's `scsiport.lib`
resolves the ScsiPort services through import records, and wlink refuses them
for `format windows vxd dynamic`* - was a symptom of linking the wrong format.
`format windows nt` links it today:

    format windows nt
    name build/vscsi9x.mpd
    option map=..., nodefaultlibs, start=_DriverEntry, offset=0x10000
    export DriverEntry=_DriverEntry
    runtime native=4.0
    file w9x-vscsi9x.obj, w9x-virtio32.obj, w9x-io32.obj
    library $DDKLIB/scsiport.lib

(`offset=0x10000` sets the image base - the value the DDK's own build used -
and `runtime native` is the subsystem selector for PE in wlink.)

Three smaller things had to be fixed on the way, each for its own reason:

1. **The ScsiPort services are `__stdcall`**: `scsiport.lib` defines
   `_ScsiPortInitialize@16`, `_ScsiPortGetUncachedExtension@12`, ... and the
   DDK's own makefiles pass `cl -Gz` (the reference 9x build does exactly
   that).  The 9x objects are compiled with `-ecd`; before that the references
   were cdecl and matched nothing in the library.
2. **wlink cannot name a symbol containing `@`** in an `export` or `start`
   directive - it starts a response file, so `start=_DriverEntry@8` opens the
   file "8".  The entry point therefore keeps the calling convention and drops
   the decoration with an explicit name template:
   `#pragma aux DriverEntry "_*"`.  The convention is what matters: the loader
   pushes two arguments and the stdcall exit is a `ret 8` (the same as
   `IDENT9X.MPD`'s entry at its AddressOfEntryPoint).
3. **`#pragma aux` port I/O emits no symbol** - it is expanded at the call
   site - so `vscsi9x.c`'s COM1 logging had nothing to call.  The six helpers
   live in `win9x/common/io32.asm` as real functions, with `ret 4` / `ret 8`
   for the stdcall caller.

`tools/mpdpost.py` is the last step of the build: wlink writes the import
module as `SCSIPORT.dll` (it takes the DDK library's member name and replaces
the extension, because to a PE writer an import always comes from a DLL), and
IOS finds a port driver by name.  The two strings are the same length, so it is
corrected in place, and the tool refuses an image that is not a 32-bit native
PE with an exported `DriverEntry` and undecorated imports.

## Installing on 9x

The class the node lives under is `SCSIAdapter` - not `SCSI` (that is the
enumerator branch the CD-ROM instances sit in, Enum\SCSI\QEMU____QEMU_DVD-ROM).
`SCSI.INF` on the 98 SE CD says so in its `[Version]` line (`Class=SCSIAdapter`,
ClassGUID {4d36e97b-...}), and the in-box IDE port driver's class is `hdc` in
the same way.  `tests/win9x_deploy.py` wrote the node under
`Services\Class\SCSI\0000`, which IOS never looks at.

The miniport is an **IOS port driver**, the same kind of thing `SCSIPORT.PDR`
is.  Microsoft's own 9x INFs on the CD (the Adaptec `asc3550.mpd` one, the
M-Systems `trueffs.pdr` one) and RDC's `IDENT9X.INF` all say the same two
values on the device node, and `DestinationDirs` `12`:

    DefaultDestDir = 12            ; the comment in MS's own INF: IOSUBSYS directory

    [IOS]
    HKR,,DevLoader,,*IOS
    [Adapter]
    HKR,,PortDriver,,VSCSI9X.MPD

DirID 12 is `WINDIR\SYSTEM\IOSUBSYS` (confirmed from the 98 SE CD: that is
where `SCSIPORT.PDR` ships).  `win9x/scsi/vscsi9x.inf` is that file for
virtio-scsi; the hardware IDs are `PCI\VEN_1AF4&DEV_1004` (transitional) and
`PCI\VEN_1AF4&DEV_1048` (modern-only - the modern numbering is `0x1040` + the
virtio device id), with `SUBSYS_00081AF4` (the subsystem device id carries the
virtio type, 8 = scsi; QEMU reports `1af4:0008` for `virtio-scsi-pci`).

**Both transports are claimed**, and that is a policy change: the first INFs
listed only the legacy ids, on the reasoning that a modern-only function has
capability-list BARs instead of the 0.9.5 window "this driver drives".  The
*driver* drives both, though - `win9x/common/virtio32.c` branches on
`v->modern` for the queue registers, the notify doorbell and the device's own
configuration (`v32_cfg_read8/16/32`), so the same `.MPD` runs on a function
with no I/O BAR at all.  Claiming only the legacy ids meant that a machine
handed the modern-only function - which is what QEMU does when the function sits
behind a PCIe port (`disable-legacy=on`), and what a Proxmox guest gets - was
offered no driver at all, at the one moment it matters: a fresh install whose
disk is on that controller.  `tools/check_pitfalls.py` (`INF-MODERN`) now fails
a build where one transport is claimed and the other is not, for all three
device-noded drivers, and `INF-OEMSETUP-IDS` compares the two id sets of a
device family (`1004`+`1048`, `1001`+`1042`) between the setup disk and the
per-driver INFs.

For the headless test rig, `tests/win9x_deploy.py` does the same thing without
the wizard: the .MPD goes into `WINDOWS/SYSTEM/IOSUBSYS` with mtools while the
VM is stopped, a `.REG` with the two values is dropped on the disk, and a
`.BAT` in the Startup folder runs `REGEDIT /S` at the next boot.  The driver
logs to COM1, so the result is read without a display.

### The setup-time route: OEMSETUP.INF

Everything above assumes 98 is already installed.  When it is *not* - when the
machine has to be installed *onto* a virtio-scsi or virtio-blk disk - the same
miniport has to be offered to 98's **setup**, because 98 wants a protected-mode
driver for the controller of its own system disk before it is finished.  With
none it leaves that disk in MS-DOS compatibility mode (INT 13h, which is how
SeaBIOS booted it) and the first PnP pass has a controller nothing can claim -
the state the Proxmox report in STATUS.md round 8b died in, with no `Enum\PCI`
instance in the hive at all.

A 9x setup driver disk is one file, and 98 reads exactly this name off it:
`OEMSETUP.INF`.  It is `win9x/oemsetup/oemsetup.inf` in the tree and
`OEMSETUP.INF` on the released floppy and CD (the same tree `tools/mkmedia.py`
builds them from, so the two cannot drift).  Its shape is Compaq's setup-time
SCSI disk on the 98 SE CD (`drivers/storage/compaq/oemsetup.inf`) with one
difference worth knowing: a setup disk's `[Version]` says
`Signature="$Windows 95$"`, where the per-driver INFs meant for Add New
Hardware / Device Manager say `$CHICAGO$`.  Both write the same two values, so a
device installed either way ends up identical:

    DevLoader  = *IOS
    PortDriver = VSCSI9X.MPD

`tools/check_pitfalls.py` (`INF-OEMSETUP-IDS`) fails the build if the hardware
ids in `OEMSETUP.INF` drift from the ones in `VSCSI9X.INF`/`VBLK9X.INF`: they
have to match, or setup offers a driver for a device that is not there.

## Test rig

`tests/win9x_install.py` builds a 700 MB image, partitions it on the host
(with `tools/mbr.asm` as boot code - a partition table alone is not a bootable
disk), runs setup unattended from the CD with an `MSBATCH.INF` carrying the
product key, and drives the few dialogs setup insists on over QMP
(`--drive` accepts the EULA).  `--resume` boots the installed disk, which is
also how an interrupted install is continued.  Product key for the archive.org
98 SE ISO: `K4HVD-Q9TJ9-6CRX9-C9G68-RQ2D3` (the ME ISO's advertised key is
rejected by ME setup itself).

**A 98 SE machine installed and booted on 2026-12-23** (desktop, taskbar and
Start menu; `build/d4.png`), after two rig bugs that had made it impossible:

* the volume was formatted `-h 255 -s 63` while QEMU's BIOS reports 16 heads x
  63 sectors.  98's boot sector reads the BPB to find IO.SYS, so it read the
  wrong sectors and the machine stopped at **"Disk I/O error / Replace the
  disk, and then press any key"** - the disk had never been bootable, and with
  the setup floppy always first setup could only ever loop (it re-ran the text
  phase, EULA included, for as long as anyone watched).  The FAT does not
  depend on the geometry, so the two BPB words and the partition entry's end
  CHS were corrected in place and `build_disk()` now formats 16x63;
  `tests/win9x_deploy.py --geometry` reports the mismatch and `--fix-geometry`
  repairs it.
* setup's GUI phase stops at **"You must provide computer and workgroup names"**
  (and at the first login at the Add New Hardware wizard for the monitor) and
  waits - `MSBATCH.INF` needs a `[Network]` section for the name and workgroup,
  and the wizard is dismissed with Esc.

**The installed machine is kept, not rebuilt.**  An unattended install takes
the better part of an hour under TCG, needs the retail ISO and a product key,
and every test wants the same starting point.  So `build/win9x.img` is
snapshotted once as an xz-compressed `images/win98se-base.img.xz` (~220 MB),
**on the machine that runs the 9x tests** - it is a copy of Windows, so it is
gitignored and not part of the tree - and

    tests/win9x_install.py --snapshot        # the install -> the base image
    tests/win9x_install.py --restore-base    # the base image -> build/win9x.img

unpack it into `build/win9x.img`, which `--start` and `--resume` do themselves
when the disk is missing.  Tests always work on that copy, so a clean machine
is one file copy away - and `tools/check_pitfalls.py` refuses a commit that
tries to track the image at all (images/ is gitignored).

`tests/win9x_deploy.py` then puts a driver in and watches it run:

    tests/win9x_deploy.py --stop
    tests/win9x_deploy.py --install build/vscsi9x.mpd
    tests/win9x_deploy.py --start --virtio-scsi build/scsi0.img
    tests/win9x_deploy.py --serial --wait 180

`--scan` looks in `SYSTEM.DAT` for the virtio function (the strings around the
hardware id), which is how the device node and its instance number can be
found without a display.

## Where the deploy stands (2026-12-23)

The machine installs, boots and shuts down, `vscsi9x.mpd` is in
`WINDOWS\SYSTEM\IOSUBSYS` (next to `SCSIPORT.PDR`), and the registry node is
in the hive with both halves of the recipe - `DevLoader=*IOS` /
`PortDriver=VSCSI9X.MPD` and, because a node without them is an orphan, the
identity values (`HardwareID`/`CompatibleIDs` as multi-strings of
`PCI\VEN_1AF4&DEV_1004...`, `ClassGUID`, `DeviceDesc`, `Class`).  COM1 stays
empty: **IOS still does not load the miniport**.

**The missing value is `MatchingDeviceId`.**  Read out of the machine's own
hive with `tools/dumphive.py` (`tests/win9x_deploy.py --scan` dumps the tree
with `REGEDIT /E`), the in-box IDE controller - which *is* a working IOS port
driver - carries:

    [HKEY_LOCAL_MACHINE\System\CurrentControlSet\Services\Class\hdc\0000]
    "DriverDesc"="Standard IDE/ESDI Hard Disk Controller"
    "DevLoader"="*IOS"
    "PortDriver"="ESDI_506.pdr"
    "InfPath"="MSHDC.INF"
    "MatchingDeviceId"="*PNP0600"

`MatchingDeviceId` is what CONFIGMG matches a detected device against, and only
a device bound that way gets an Enum entry (whose `Driver` value points back at
the class node).  **And it has to be written escaped**: in a REGEDIT4 file a
lone backslash is an escape character, so `"PCI\VEN_1AF4..."` is syntactically
invalid and REGEDIT drops the *whole line* without a word - the hive then has
the node with every value except the one that matters, which is what the first
two test runs showed.  The .REG text must read `"PCI\\VEN_1AF4..."`.  The first deploy wrote the *Enum entry's* vocabulary
(`HardwareID`, `CompatibleIDs`, `ClassGUID`) into the class node instead: the
values landed in the hive, the machine booted, and nothing was ever bound - so
IOS was never asked to load anything.  `tests/win9x_miniport.sh` is the
two-boot acceptance test (import, then load) and `tests/win9x_deploy.py
--keys/-–stop` drive the guest between them.  The next step is therefore to install the
driver **once through the GUI** - Device Manager or Add New Hardware with
`win9x/scsi/vscsi9x.inf` (the rig already drives the guest over QMP; the wizard
needs a handful of clicks, which QMP's `input-send-event` can do) - and to
snapshot `WINDOWS\SYSTEM.DAT` before and after (`tests/win9x_deploy.py --scan`
copies it; the rig's `--ls`/mtools can pull it out).  A diff of the two hives
says exactly which keys SetupX adds, and those can then go back into the
deploy's `.REG`, making the whole loop headless again.

Two things the first attempt taught, both now in the rig:

* **A virtio disk must not be attached when the machine starts.**  SeaBIOS
  boots every hard disk it finds and its attempt at that one hangs - inside
  SeaBIOS, before the boot sector is even reached (`Booting from Hard Disk...`
  and then a frozen screen, the CPU spinning in real mode; the memory at
  0x7C00 still holds SeaBIOS code, so the MBR was never copied).  The fix is
  the `device_add` hot-plug the DOS rig already uses for virtio-blk:
  `--hotplug-scsi IMG` attaches the drive to QEMU as an unattached drive and
  adds the controller and the disk over QMP once the firmware is done.
* **The monitor wizard is back at every boot** (no monitor driver, so PnP
  retries), and the "Welcome to Windows 98" window is there too: both have to
  be dismissed with Esc before key-driven automation, which is what the
  deploy's shutdown sequence does.

## What is next

* finish the deploy loop above, then confirm it end to end: `vscsi9x.mpd`
  loaded by IOS, `VSCSI9X: found virtio-scsi at io ...` on COM1, and a disk
  visible to 9x;
* `vblk9x.mpd` (virtio-blk translated to SCSI CDBs, the way IDENT does ATA
  with IDE) - the same shape, mostly reuse;
* `vrng9x.vxd` - the entropy device needs **no** imports at all (VMM services
  only, device id 1), so it stays an ordinary LE VxD built with wlink and is
  the natural next piece after the miniport works.  It is written and it
  deploys (`tools/build_win9x.sh rng`, then `tests/win9x_deploy.py --inject
  build/vrng9x.vxd:WINDOWS/SYSTEM/VRNG9X.VXD` and `--system-ini-device
  VRNG9X.VXD`), but it does not log on COM1 yet, i.e. it is not verified.  What
  that took so far, and what is left:
  - the LE entry point must be the **DDB**, not a function (pointing it at
    `DriverEntry` makes 9x report the file as damaged), and for a *static* VxD
    the work then has to happen in `DDB_Control_Proc`'s `SYS_DEVICE_INIT` - the
    control proc must therefore be in the DDB *initializer* (setting it from an
    entry point that is never called does nothing);
  - `SYSTEM.INI` mixes LF and CRLF line endings, so an edit that splits on CRLF
    only puts `device=` into the wrong section and the VxD is never loaded (that
    was one full boot cycle); `--system-ini-device` normalises them now;
  - next: read `C:\BOOTLOG.TXT` after a boot with the entry in `[386Enh]` - it
    lists every VxD 9x loaded, which says whether the file is rejected, ignored
    or loaded-but-silent; then check the `_PageAllocate` path (VMM service 83,
    `vmmsvc.asm`) if the log says the driver ran but found no memory.  Read it
    after a *clean* shutdown and on a freshly restored disk: a hard-killed 9x
    leaves the working image's FAT unreadable ("Error reading FAT"), and the
    last attempt lost its boot log that way (`--restore-base`, deploy, boot,
    shut down from the Start menu, then read).


## A VxD's control procedure is not a C function (2026-12-23)

The entropy device loaded and stayed silent, and this is why: `DDB_Control_Proc`
was set to a C function.  VMM does not call that field as a C function - it is
a **VxD procedure**:

    ebx = VM handle, eax = system control message, esi = reference data,
    edi = the message's parameter; the answer goes back in eax, `ret` with no
    stack arguments (the DDK's own dispatcher ends with `clc / ret` -
    INC_WIN98_VMM.INC, End_Control_Dispatch)

so a compiled C prologue reads arguments from a stack VMM never wrote, and its
`ret 16` pops VMM's own frame away.  `win9x/common/vxdctl.asm` is the
trampoline that bridges the two (it forwards the four registers as normal stack
arguments to the C handler and returns its value with the carry clear), and
every VxD in the tree links it.  The C handler is named `Vxd_Control_Handler`
and carries `#pragma aux ... "_*"`, because the trampoline is assembly and
cannot spell a `@16` decoration.

The same review turned up the other thing to watch on a VxD: the DDB's
initialiser stores the trampoline's *offset within its object* (the map file
shows `0003:00000052  _Vxd_Control_Entry`), which is only correct if the loader
applies an LE fixup to that field.  `tools/dumple.py` prints the DDB it finds
and warns when the control procedure does not land inside a plausible object,
and `tests/win9x_console.sh` is the experiment that settles it on a real boot.

## The VxDs that need no DDK

Three VxDs are built and deployed from this tree, all of them with the same
shape (a DDB, the trampoline, VMM services only, COM1 logging, a poll from a
VMM time-out when they need one):

    tools/build_win9x.sh serial      # vscon9x.vxd   virtio-console
    tools/build_win9x.sh input       # vinput9x.vxd  virtio-input
    tools/build_win9x.sh rng         # vrng9x.vxd    virtio-rng

and they are installed with plain file operations, because a static VxD needs
nothing else:

    tests/win9x_deploy.py --inject build/vscon9x.vxd:WINDOWS/SYSTEM/VSCON9X.VXD
    tests/win9x_deploy.py --system-ini-device VSCON9X.VXD

which is what `tests/win9x_console.sh` and `tests/win9x_input.sh` do.


## Installing a VxD on 98: the registry, and reading BOOTLOG.TXT honestly

Every VxD attempt before this round put `device=<file>` into SYSTEM.INI's
[386Enh] and copied the file into `WINDOWS\SYSTEM`; the VxD then did nothing.
Windows 98's own hive carries **37 `StaticVxD` values** under
`HKLM\System\CurrentControlSet\Services\VxD\<name>` (NDIS's is
`StaticVxD = "ndis.vxd,ndis2sup.vxd"`), which is where the migrated static VxD
list lives, and the DDK's own INFs install a VxD exactly that way:

    HKLM,System\CurrentControlSet\Services\VxD\SMCLIB,StaticVxD,,"SMCLIB.VXD"
    HKLM,System\CurrentControlSet\Services\VxD\SMCLIB,Start,1,00

(`SRC_SMARTCRD_VXD_BULLTLP3_BULLTLP3.INF`, and HP's scanner INF for `Hpsjvxd`).
`tests/win9x_deploy.py` writes that form now - `--services-vxd NAME:FILE`, and
`--vxd-deploy NAME:FILE --vxd-deploy-file F.VXD` for the whole install (file,
registry key and, belt and braces, the classic [386Enh] line, since a VxD named
in both places cannot be missed by either loader).

**BOOTLOG.TXT has to be treated with care.**  It is the file that says whether
9x loaded a VxD (`Loading Vxd = ...`, then `LoadSuccess`/`LoadFailed`), but 9x
only writes it when `[Options] BootLog=1` is in `C:\MSDOS.SYS`.  Copies taken
from this image after three different boots were **identical byte for byte**: it
was a leftover, and reading it as evidence produced a wrong conclusion once
("VMM never even tried to load our file").  `tests/win9x_deploy.py --boot-log
on` sets the switch, and both VxD tests use it, so the next boot writes a log
that can be trusted - the first thing to grep after any "my VxD does nothing".

## virtio-net on 9x: the boot that failed (2026-12-23) - **resolved the same evening**

The failure below was a hand-written `Enum` entry that made the Net class
loader start the driver from a node the machine's own enumerator had not
produced; with the registry values the driver needs and a boot-log run it was
bisected, and `tests/win9x_net.sh` now PASSes (the driver prints its
`DriverEntry`, `NdisMRegisterMiniport -> 00000000` and its banner -
`docs/net-9x.md` has the log).  The section is kept because the bisection order
in it is the procedure to use when the *next* registry experiment goes wrong.

The first full run of `tests/win9x_net.sh` ended in a **failure with a clear
shape**, and it is worth writing down because it is the state to continue from:

* **boot 1 is clean**: the StartUp `.BAT` runs at the desktop and says so on
  COM1 (`V9X-NET: registry imported`, `V9X-NET: VNET9X.SYS in
  WINDOWS/SYSTEM`), and `C:\VNET9X.OK` is on the disk;
* **boot 2 never reaches the desktop**: the screen is
  `Windows protection error.  You need to restart your computer.`, which is why
  the keyboard-driven shutdown has nothing to drive and the rig has to force the
  machine down;
* the hive after boot 2 has the Net class node (`VNET9X` x5), the
  `MatchingDeviceId`, and the hand-written `Enum` entry with its
  `Driver="Net\0000"` back-pointer - and **no `Enum\PCI` branch**, i.e. this
  install still has not enumerated a single PCI function itself (the same
  observation the storage driver's round made);
* `BOOTLOG.TXT` (as it turned out, a **leftover** - see the note above; it says
  `ndis.vxd` loads and initialises successfully, which is true of every boot
  here, but it is not boot 2's log).  What boot 2 does prove is the screen and
  the empty COM1: the miniport's `DriverEntry` is never called, since its first
  act is a COM1 banner.  A `--boot-log on` run is needed for the load list of
  the failing boot itself, and that is the first thing to do next.

The next step is the bisection the rig now supports, because it separates the
three things that were introduced at once:

    tests/win9x_deploy.py --install-net-file build/vnet9x.sys   # file only
    tests/win9x_deploy.py --install-net build/vnet9x.sys --net-no-enum
                                                                # + class node
    tests/win9x_deploy.py --install-net build/vnet9x.sys        # + Enum entry

whichever of the three boots cleanly and whichever produces the protection
error says whether the trigger is the file itself being picked up by the Net
class loader, the class node's values, or the `Enum` entry.  (A hand-written
`Enum` entry is the least likely candidate: the storage driver's deploy wrote
one too and that machine booted.)
