# virtio9x - status

Guest drivers for VirtIO devices (blk, scsi, rng, net, serial, input, gpu, 9p)
for FreeDOS, MS-DOS and Windows 95/98/Me.  Everything below lives in
`~/win98/virtio9x`.

This file is the driver-by-driver detail (what is verified, and the bugs found
on the way).  Start at `README.md` for the status table and a quick start, and
`docs/RUNBOOK.md` for how to build, boot and debug each of the rigs.

## 2026-12-25 (round 8b): the release INF offered the class 9x does not have

A user installed Windows 98 SE in Proxmox (pc-i440fx-11.1, pentium 2, 256 MB,
`virtio-scsi-single` holding the 32 GB system disk, a virtio NIC, the 98 SE CD
in `ide2` and **our release ISO in `ide0`**) and got, after the file copy, in
the "installing hardware" phase:

    A fatal exception 06 has occurred at 001D:0000001B.
    The current application will be terminated.

That is an invalid opcode in *ring 3* at an offset of 0x1B - a call through a
near-null code pointer - and it is not the `... in VXD <NAME>(01) + offset`
form, so 9x does not attribute it to a VxD.  It repeats on every boot:
`BOOTLOG.TXT` and `BOOTLOG.PRV` both end on the same line, the Default Monitor
node, i.e. at the first user-mode PnP pass.

### What the machine's own registry says

`C:\WINDOWS\SYSTEM.DAT` (2.3 MB, copied off the zvol) contains **no `Enum\PCI`
instance at all** - not the QEMU VGA (`VEN_1234&DEV_1111`), not the IDE
(`VEN_8086&DEV_7010`), and no trace of ours (`VSCSI9X`, `VNET9X`, `VGPU9X`,
`1AF4`: all zero hits; the one hardware-id string in the whole hive is an
in-box `PCI\VEN_1179&DEV_0701`).  `WINDOWS\SYSTEM\IOSUBSYS` holds only in-box
files.  So on that machine nothing of ours was ever installed or loaded: 98
dies during its *first* PCI enumeration, before a device node could be written
- and our media is only in the picture because that is where the driver came
from.

### What was ours, and is now fixed

Both storage INFs shipped `Class=SCSI` - **the NT name**.  9x's class key is
`SCSIAdapter`: the DDK says so itself (`REGSTR_KEY_SCSI_CLASS` in
`INC_WIN98_REGSTR.H`), and all eight storage INFs Microsoft shipped on the 98
SE CD declare it (`drivers/storage/advansys/asc3550.inf`,
`.../compaq/oemsetup.inf`, `.../qlogic/ql400/qlogic.inf`, ...).  The rig's own
node writer had used `SCSIAdapter` from the start (`tests/win9x_deploy.py`,
`CLASS`), so the *release* and the *rig* disagreed about where the device node
goes - and only the rig's spelling is the class IOS resolves.  An installer
that is handed a class 9x has no handler for is a good way to end up calling a
class installer that is not there, which is what 001D:0000001B looks like.

`win9x/scsi/vscsi9x.inf` and `win9x/blk/vblk9x.inf` now say `Class=SCSIAdapter`.
Three rules keep it that way: `INF-SCSI-CLASS` (the class must be
`SCSIAdapter`), `INF-DEVLOADER` and `INF-PORTDRIVER` (the two values that make
IOS load the file - the AdvanSys INF and Compaq's setup disk write them the same
way we do).  Verified by reverting one INF and watching the rule fire.

### Reproduced, and what it rules out

Our own installed 98 SE image, booted with that machine's device set (i440fx,
pentium 2, 256 MB, virtio-scsi + virtio-net + the release ISO in a CD drive),
reaches the desktop and sits at the Add New Hardware wizard - with the
*transitional* transport and with `disable-legacy=on` (`VGPU9X: no virtio-gpu
device on the PCI bus (devices seen: 2)` on COM1).  So the devices and the
media alone do not kill 98.  The structural difference that is left: on the
Proxmox machine **the system disk is on the virtio-scsi controller**, which
SeaBIOS reads for setup and 98 can never enumerate - the state this pack exists
to remove.

### The setup disk - the install route that was missing

`win9x/oemsetup/oemsetup.inf` is new, and it reaches the user as
`OEMSETUP.INF` on the floppy and the CD (and in the archives): that is the one
name 98's *setup* reads off a driver disk, and so the only way to give setup a
driver for the controller it is installing onto.  The shape is Compaq's
setup-time SCSI disk on the 98 SE CD (`drivers/storage/compaq/oemsetup.inf`),
with the difference that matters: a setup disk's `[Version]` says
`Signature="$Windows 95$"`, where the INFs meant for Add New Hardware and
Device Manager say `$CHICAGO$`.  Both forms write the same two values
(`DevLoader,,*IOS` and `PortDriver,,<file>.MPD`), so a device installed either
way ends up identical.

Four checks keep it honest:

* `INF-OEMSETUP-SIG` / `-CLASS` / `-IOS` / `-IDS` in `tools/check_pitfalls.py`:
  a setup disk is a setup disk, it declares `Class=SCSIAdapter`, it names IOS
  as the loader, and **its hardware ids have to match `VSCSI9X.INF` and
  `VBLK9X.INF`** - seen from either side, because drift there means setup
  offers a driver for a device that is not there;
* `tools/check_images.py` now reads the *contents* of the media back - a
  floppy's FAT12 root directory and the cluster chain behind a file, an ISO's
  root directory and a file's extent, with no mtools and no ISO library - and
  fails if the 9x media do not carry the install set, or if any storage INF
  *inside* them does not say `Class=SCSIAdapter`.  It immediately caught the
  release built an hour earlier missing `OEMSETUP.INF`, which is the point.

### Both virtio transports claimed, not just the legacy one

The INFs listed only the legacy ids (`1af4:1004`, `1af4:1001`, `1af4:1000`) on
the reasoning that a modern-only function has capability-list BARs instead of
the 0.9.5 I/O window "this driver drives".  The driver drives both:
`win9x/common/virtio32.c` branches on `v->modern` for the queue registers, the
notify doorbell (`notify_off_multiplier`) and the device's own configuration
(`v32_cfg_read8/16/32`), so the same code runs against a function with no I/O
BAR at all.  Measured, not asserted - the VxDs have been run against a
modern-only function (virtio-input is modern-only, `1af4:1052`), and the pack's
DOS drivers ship a modern build.

What that cost: a machine handed the modern-only function gets *no driver
offered* - it is not "the driver fails", it is "the installer never matches" -
and the machine that matters is a fresh install whose disk is on a modern-only
virtio controller, which is exactly what Proxmox hands a guest
(`disable-legacy=on` is the default for a virtio function behind a PCIe port).
So `VSCSI9X.INF`, `VBLK9X.INF`, `VNET9X.INF` and `OEMSETUP.INF` claim both
(`1048`/`1042`/`1041` next to `1004`/`1001`/`1000`), the network INF grows a
second model section because `Ndi\DeviceID` has to name the id of the function
actually present, and `INF-MODERN` in `tools/check_pitfalls.py` fails a build
that claims one transport and not the other.

### Next

* the isolation test on the reporting machine (`qm set 212 --ide0 none`, boot):
  it boots, the media is the trigger; it still dies, the boot-controller state
  is;
* install 98 onto a virtio-scsi disk *with* this disk to hand, and see what
  setup does with an `OEMSETUP.INF` it can actually use - the piece of the
  pack that has never been exercised on a real setup.

## 2026-12-25 (round 8): the release gets media (a bootable floppy and CD)

A `tar.zst` and a `zip` are a *release* but not an *install*: a DOS machine has
no tar, no zip and no zstd, a 9x machine has no unzip before Windows is up, and
neither can `git checkout` anything.  What they can be given is a floppy and a
CD.  This round adds both to every release, from the same staged tree the
archives are packed from.

### What was added

| Piece | Where | Verified by |
|---|---|---|
| `tools/mkmedia.py` - `floppy`: a 1.44 MB FAT12 image via mtools.  The DOS one carries the FreeDOS kernel and shell out of `$FD_BOOT` plus the drivers and a `FDCONFIG.SYS`; the 9x one is a data floppy | `tools/` | booted in QEMU (DOS) / `mdir` (both) |
| `tools/mkmedia.py` - `iso`: a real ISO-9660 (level 2, `DOCS/`), written by hand - no genisoimage/xorriso anywhere here - and, for DOS, an **El Torito boot catalog** whose boot image is that floppy | `tools/` | `pycdlib` reads it back; QEMU boots the CD |
| `tools/make_release.sh` builds both per side and fails the run if they cannot be built; `SHA256SUMS` and the Forgejo upload cover them; CI uploads `*.img` and `*.iso` | `tools/`, `.forgejo/workflows/ci.yml` | `tools/make_release.sh all` -> 8 files |
| `tools/check_images.py` reads the media back the way a **BIOS** does: the floppy's boot record and BPB, and the ISO's El Torito chain end to end | `tools/` | `tools/sast.sh` (PASS) |

The DOS floppy **boots a machine with the drivers already loaded**.  Its
`AUTOEXEC.BAT` writes `V9X-MEDIA-BOOT-OK` to COM1, which is how the claim is
measured rather than asserted: `tests/media_check.sh` boots the floppy with
`-fda` and the CD with `-cdrom` (headless QEMU, COM1 to a file) and fails if
that line does not turn up.  It runs in CI's `release` job, after the packing.
The DOS CD carries the same files plus `DOCS/` and boots from the same floppy
as its El Torito image.

### What the measurements found

**1. `VIRTCON.SYS` with no virtio-serial device does not return from INIT.**
A floppy whose `FDCONFIG.SYS` loaded all eight drivers stopped dead at that
line; booting each driver on its own in turn showed it was the only one (the
other seven drop out cleanly and AUTOEXEC runs).  With a `virtio-serial-pci`
device attached the same floppy boots.  This is the open item `README.md`
already names for that driver (its host->guest direction), now with a boot
that hangs on it as the symptom.  The shipped `FDCONFIG.SYS` therefore leaves
the line **commented out**, with the reason written beside it, and the file is
still on the disk.

**2. Three off-by-ones in the El Torito boot record, each silent.**
ECMA-119 puts the boot record descriptor's fields at `BP1` type, `BP2-6`
`"CD001"`, `BP7` version, `BP8-39` boot system identifier - so in 0-based
offsets the identifier is **7..38**, not 8..39 - and SeaBIOS looks for exactly
`"CD001\x01EL TORITO SPECIFICATION"` with `strcmp`.  The catalog pointer is at
offset **71** (`*(u32*)&buffer[0x47]`), not 72.  And the initial entry's *load
RBA is the boot image's CD block number*, not a count of 512-byte units: it is
what `genisoimage` writes (`get_733(de->isorec.extent)`) and what SeaBIOS reads
(`dop.lba = lba`, with the floppy emulation adding `op->lba / 4`).  With all
three wrong the ISO was valid ISO-9660, `pycdlib` listed its files happily, and
SeaBIOS printed `Booting from DVD/CD...` and jumped into whatever was four
times too far into the disc (`handle_05` in a loop in the debug log).  Each is
now checked by `tools/check_images.py`.

**3. A slice assignment to a `bytearray` that is a different length *resizes*
it.**  `val[4:4+23] = b"virtio9x boot catalog"` (21 bytes) took two bytes off
the 32-byte validation entry - and then `val[30]` raised `IndexError`.  The
same shape in the boot record descriptor (`br[8:8+23] = b"EL TORITO
SPECIFICATION"`, a 22-byte string into a 23-byte slice) removed one byte from
the 2048-byte descriptor, which then shifted everything in the image.  Both are
exact-length assignments now, and the function asserts the image's length
before writing it, because the failure is otherwise invisible.

**4. The ISO-9660 directory records, read back by an independent parser.**
The first image had the '.' entry named after the directory itself (`DOCS`
inside `DOCS`), which `pycdlib` reported as *"Failed adding duplicate name to
parent"* - the reader was right and the image was wrong.  The first two records
of a directory are '.' and '..', with identifiers `0x00` and `0x01`; neither is
the directory's own name, and '..' is not `0x00`.  That is also what the level-2
naming (`86BOX-VIRTIO-BUGS.MD`, upper-cased and truncated to 31 characters)
is verified against, file by file.

### The release

`tools/make_release.sh` now produces, per guest: `tar.zst`, `zip`,
`-floppy.img` and `.iso` - eight files and `SHA256SUMS`.  The media are built
from the staged tree the archives are packed from, so they cannot drift from
it, and a media build that fails now fails the run (python3 and mtools are the
dependencies; the DOS side also needs `FD_BOOT`).

They are **reproducible** like the archives, and getting there was one more
measurement: `SOURCE_DATE_EPOCH` (set by `make_release.sh` from the commit)
dates every ISO field, but `mformat` does *not* honour it for the FAT volume
serial number - `mformat` derives that from the clock, so two builds in the
same second matched and two a second apart differed by exactly four bytes
(`cmp -l` on two 1 474 560 byte images).  `mkmedia.py` therefore passes `-N`,
and the media are byte-identical across runs.

## 2026-12-25 (round 7): the Python gets a linter, and the linter earns its place

Round 6 gave the C side a gate (cppcheck, `gcc -fanalyzer`, the project's own
pitfall rules).  The Python had none: `tools/sast.sh` ran `py_compile`, which
reads a file and never questions it - and the Python is where the *rigs* live,
the longest files in the tree (`tests/win9x_deploy.py` is the driver deploy,
`tests/dos_harness.py` the DOS machine).  A bug in a rig does not fail a build;
it fails quietly, by reporting that a driver did not come up when the truth is
that the rig never started the machine.  This round adds **ruff** for that
half of the tree and proves it is looking at something.

### What was added

| Piece | Where | What it does |
|---|---|---|
| `ruff.toml` | tree root | the rule set, chosen for *bugs* and not style: pyflakes (F), bugbear (B), the real pycodestyle error groups (E4/E7/E9), comprehensions (C4), implicit string concatenation (ISC), ruff's own (RUF), pygrep-hooks (PGH).  Every rule that is switched off is switched off with the reason next to it |
| `tools/check_linters.py` | `tools/` | the self-test: four short files - an undefined name, a closure over a loop variable, an unused import, and one clean file - and it fails unless ruff reports the three and only the three.  "A linter that runs on nothing passes" is the one way a gate becomes a decoration, and this is the answer to it |
| section 2e/2f of `tools/sast.sh` | `tools/` | runs both, before the quick exit, so the pre-commit hook (`tools/install_hooks.sh`) runs them too |
| `tools/ci_deps.sh ruff` | `tools/` | fetches the ruff release binary (Debian has no package for it) into `~/tools/ruff/ruff`, which is where `sast.sh` looks after `command -v ruff`; the CI `sast` job calls exactly this |
| `.forgejo/workflows/ci.yml` | `.forgejo/` | the `sast` job fetches ruff and then runs the same `tools/sast.sh`, so the local lint and the CI gate are one script |

### What the linter found on the way (all fixed)

* **A dead environment variable that looked live.**  `tests/win9x_install.py`
  read `WIN9X_DISK_ONLY` into a local and never used it - an env var that an
  operator could set, believing it did something, with no effect and no
  warning (F841).  Removed; `--resume` is the switch that actually boots the
  installed disk.
* **Two closures that would read the wrong image.**  `tools/dumple.py` built
  its two header readers with `u32 = lambda o: ... d ...` *inside* the
  per-file loop, closing over the loop's `d` (B023).  It is correct today only
  because they are called immediately; the fix binds the image (`d=d`) so the
  next reader of that file cannot get it wrong.
* **Five header fields read and thrown away** in the same file (F841) - the LE
  module version, the ESP, the entry table, the non-resident size.  Kept (they
  document the layout) and marked `_`-prefixed, which is ruff's own signal for
  "read for the offset, not for the value".
* **A dead suppression.**  `tools/vxdpost.py` carried `# noqa: E402` on an
  import ruff does not flag (an import after a `sys.path` change); the same in
  `tests/gpu_pixels.py` (`BLE001`).  Both were dead comments that would have
  hidden a real one next to them (RUF100).
* **Four places where a string spanning two lines read as concatenation**
  (`tests/dos_harness.py`, `tools/vxdpatch.py`) - the exact shape a *missing
  comma* has (ISC004/ISC002).  Parenthesised.
* Smaller: an unused `import json` and `import socket` (F401), an unclear
  `and`/`or` precedence in `tools/check_tests.py` (RUF021), a local assigned
  and never used in `tools/dumppe.py` (F841).

None of these was on a driver's hot path - that is the point.  The C gate of
round 6 exists because a driver bug costs a boot; this one exists because a
*rig* bug costs a green result that means nothing, and those are the ones that
survive.

### The release bundles

The four download archives (`tools/make_release.sh`: a `tar.zst` and a `zip`
per guest, with `MANIFEST.txt` and the documentation inside each) were rebuilt
for this commit, both sides: the DOS drivers and tools from `tools/build_dos.sh
all`, the five VxDs and the three miniports (the two SCSIPORT ones need the
closed 98 DDK, which this machine has) from `tools/build_win9x.sh all`.

## 2026-12-25 (round 6): the SCSI layer above virtio-scsi, and the linter that would have caught a bug

Round 5 named the three things missing above `VSCSI.SYS`: **no ASPI** (no
pass-through), **no CD-ROM** (`MSCDEX`, 2048 byte blocks) and **no support for
a device whose logical block length is not 512** (a CD-ROM's 2048, a 4Kn
disk's 4096).  This round is those three, plus the tooling they asked for.

### What was built

| Piece | Where | Verified by |
|---|---|---|
| `VCDROM.SYS`, a CD-ROM device driver for `MSCDEX.EXE` | `dos/scsi/vcdrom_drv.c`, `dos/scsi/vcdrom_hdr.asm` | `tests/run_all.sh cdrom` |
| `VASPI.SYS`, an ASPI manager (pass-through) | `dos/scsi/vaspi_drv.c`, `dos/scsi/vaspi_hdr.asm` | `tests/run_all.sh aspi` |
| 4Kn (4096 byte block) disks in the block driver | `dos/blk/vblk_drv.c` | `tests/run_all.sh disk4k` |
| `scsi_rw_blocks()` / `scsi_passthru()` - one transfer path in the device's block length, and one pass-through | `dos/common/vscsi.c` | the three tests above |
| `tools/check_images.py`, `tools/check_tests.py`, three new rules in `tools/check_pitfalls.py`, cppcheck and `gcc -fanalyzer` over the whole tree, `Makefile`, `tools/install_hooks.sh` | `tools/`, `make check` | `tools/sast.sh` (PASS) |

The three drivers are thin because they share the protocol half: only the
*virtio-scsi* request format, the chain order and the sense/unit-attention
retry live in `dos/common/vscsi.c`, and every one of the three goes through
them.  Pass-through in particular is `scsi_passthru()`, which is `scsi_cmd()`:
there is no second transport to keep in step, which is the whole reason to put
it there rather than in the ASPI file.

### The bugs found on the way (all three were in the *new* code or its tests)

**1. An assembly file with no `segment` directive dies on the way back.**
`dos/tools/drvcall.asm` holds the two things a C test program cannot express:
the far call into a device driver's strategy/interrupt pair with `ES:BX` set,
and the call into the ASPI entry point.  Both build a return frame with
`push cs; push .ret; ...; retf`.  Without a segment directive NASM emits the
file into a segment of its own, the linker places that *elsewhere* in the
image, and `push cs` then pairs the caller's CS with the helper's offset: the
callee ran (the driver logged `req cmd 3`, `ioctl in fn 7`), returned, and
landed in nothing.  The symptom was a test program that printed its banner,
executed the command and died - and the fix is `segment _TEXT use16
class=CODE`.  `tools/check_pitfalls.py` rule 17 (ASM-SEGMENT) is that bug,
written down; it fires on a removed directive (checked by hand).

**2. A test whose name is misspelled fails silently.**
`tests/run_all.sh: line 362: t_v9pfat: command not found` - the default list
said `9pfat`, a run typed `v9pfat`, and the suite still reported PASS for
everything it did run.  `tools/check_tests.py` now checks the wiring: every
name in the default list has a function, every function is either in the list
or says why not, no `expect` is empty, every artefact a test loads is built by
`tools/build_dos.sh` (and a `.SYS` by a function the `all` case really calls -
that is the VNET.SYS/PKTTEST bug of round 5, which this would have caught),
and no `tests/e2e_*.txt` is orphaned.

**3. The INT 13h hook and a device the firmware is already driving.**
The three new tests were first written with the device attached at start-up
(`--role scsi-cd`, `--role scsi4k`) and *two of them hung before AUTOEXEC*: the
driver logged its whole scan and then nothing.  The cause is the one
`dos/blk/vblk_drv.c` has documented since it was written - a driver that
resets such a device leaves the BIOS's own virtqueue dead, and the next INT
13h call to that drive spins inside SeaBIOS forever.  The CD-ROM did not hang
only because SeaBIOS claims no drive for a data CD with no El Torito record.
The rig now hot-plugs all three (`--hotplug-scsi [hd|cd|4k]`), which is what
the blk/scsi/i13 tests have always done.

### The measurements, and the design decisions they forced

**FreeDOS cannot mount a FAT volume whose sectors are 4096 bytes - it hangs at
device init.**  A real 4Kn disk ships exactly that volume (a FAT with 4096 byte
sectors), so the first version of the 4Kn support exposed it as a 4096 byte
sector block device and the machine stopped right after the driver's INIT.
The measurement that settles it is the same volume with a 512 byte BPB: the
driver refuses it, `no volumes found, driver dropped`, and AUTOEXEC runs.  So
the design is the other way round - **DOS is given a 512 byte sector view of
the device** (one cached device block per disk, so eight consecutive sectors
cost one request; writes are read-modify-write) and a *volume* whose own BPB
claims larger sectors is refused with a log line:

    volume at lba 0: sectors of 4096 bytes; this DOS mounts only 512 (see STATUS.md): skipped

That is the honest split: the driver can drive a 4Kn device (it reads the
block the sector lives in), and it will not hand DOS a volume the kernel hangs
on.  `tests/run_all.sh disk4k` mounts a 4Kn disk whose volume says 512 and
reads a file off it: `C: cluster 4 bytes/sector 512 total 4081 free 4080
clusters` and `HELLO4K..TXT 23`.  A driver that assumed 512 byte *device*
blocks would read sector 0 out of the wrong 512 bytes and DOS would see no BPB
at all - which is what the refusal path shows when the rig builds the other
volume.

**How a DOS ASPI client connects (from the specification, not from memory).**
The manager is a device driver; the client **opens it by name and IOCTL-reads
(`INT 21h AX=4402h`, CX=4) the four bytes of its entry point**, then calls that
address with the address of an SRB (Adaptec's documentation, and *The
Programmer's Guide to SCSI*, listing 7-4 - both were read for this, because
the alternative is inventing an interface).  The one thing that varies between
clients is *how* the far pointer arrives: as the two words of a C far call's
argument, and both orders of those two words occur.  `VASPI.SYS`'s entry point
checks each candidate against what an SRB has to look like (a command code in
0..8, a status byte that is one of the ASPI values) and takes the first that
fits - so `tests/run_all.sh aspi` drives it both ways, and both are in the
passing line:

    ASPITEST: HA_INQUIRY (stack, segment first) status 01 ha_count=1
    ASPITEST: HA_INQUIRY (stack, offset first) status 01
    ASPITEST: manager "virtio9x VASPI" adapter "virtio-scsi     " scsi_id=7
    ASPITEST: GET_DEV_TYPE 0:0 status 01 type 0
    ASPITEST: EXEC_SCSI INQUIRY status 01 targstat 00
    ASPITEST: vendor "QEMU    " product "QEMU HARDDISK   "
    ASPIRESULT entry=1 inquiry=1 order2=1 adapters=1 devtype=1 exec=1 targettype=0 badha=1

`SC_ABORT_SRB` answers `SS_ABORT_FAIL` and `SC_RESET_DEV` answers `SS_ERR` +
`HASTAT_PHASE_ERR`, with a log line.  Both are honest: every command here
completes before the entry point returns (so there is never an SRB to abort),
and a virtio-scsi device reset is the *control queue's* task management
function, which this driver does not set up.  A client that gets `SS_COMP` for
a reset it did not get is worse off than one that is told.

**The CD-ROM driver is checked the way MSCDEX drives one.**  `MSCDEX.EXE` is
not on a FreeDOS boot floppy and is not redistributable from a Windows 98 ISO,
so `CDTEST.EXE` (`dos/tools/cdtest.c`) plays its part through exactly the
interfaces the specification defines - open the device, IOCTL 4402h for the
header address, then the IOCTL group and READ LONG straight at the driver's
strategy/interrupt pair - and reads the ISO-9660 Primary Volume Descriptor out
of the image the rig builds (`tests/dos_harness.py: make_iso()`, no
genisoimage and no xorriso needed):

    CDTEST: ioctl 7 sector size 2048
    CDTEST: ioctl 8 volume size 24 sectors of 2048
    CDTEST: sector 16 type 1 magic CD001
    CDTEST: volume id "VIRTIO9X-CD" space 24 blocks of 2048
    CDRESULT found=1 header=1 status=1 secsize=2048 volsize=24 pvd=1 pvdblocks=24 lblk=2048 term=1 mediach=0 match=1

The cross-check that matters is the last field: the driver's volume size (from
READ CAPACITY) equals the file system's (from the volume descriptor).  A
driver that answered READ LONG in 512 byte sectors would return the first
quarter of the descriptor, and "CD001" would not be there.

### What this round did *not* do

* **A disk and a CD-ROM on one controller.**  Both drivers program the request
  queue of the controller they find, and a device reset - which each does when
  it brings a device up - invalidates every queue on it, so the rig gives the
  CD-ROM its own controller.  The fix has a known shape (one driver image with
  two device headers, which the MSCDEX specification itself describes) and is
  not written.
* **The CD's audio and raw (2352 byte) reads** - refused, not implemented.
* **`SC_RESET_DEV`/`SC_ABORT_SRB`** - refused (above).
* **9x**: the miniport needed no new pass-through (9x's ASPI is generic over
  miniports, so the SRB's CDB is already sent verbatim) and no new CD-ROM code
  (the in-box CDROM class driver binds by INQUIRY) - what it needed was to stop
  trusting a 512 byte sector count for a device whose blocks are larger, and
  it now reads the block length from READ CAPACITY once and refuses a request
  whose CDB would move more than the SRB's buffer holds, rather than letting
  the device write past it.  The *positive* half - the 512-to-4096 translation
  through a bounce block, which `dos/blk/vblk_drv.c` now does for DOS - is not
  written, and the file says so.

## 2026-12-25 (round 5b): the two deep reviews, and what they found that the first pass missed

The round-5 pass reviewed the tree by hand.  Two read-only adversarial reviews
(one per guest) then went over the same ground with fresh eyes and a full
budget, and between them found **seventeen more real bugs** (and one contract
gap) - several of them in code the test suite cannot reach, which is the
category worth having a reviewer for.  Everything below was re-verified
against the source before it was touched; one of the two reviews' findings was
checked and **refuted** (see the end).

### The DOS side

* `dos/common/vfat.c` - **the 8.3 alias could be 13 characters in a 13 byte
  buffer.**  With a generation suffix ("~NN") the base was capped at 6, so
  `readme` + `~01` + `.txt` = 13 characters: `cand[13]` (one past the array)
  and then `alias[13]` - and `alias` is followed by the entry's `parent` byte,
  so a name that needed a suffix was **re-parented into the wrong directory**.
  Two host names whose aliases collide and that end in a three character
  extension are enough (the compare is case-insensitive, so `README.TXT` next
  to `readme.txt`).  The base now gives way at 5 and `m` is capped at 12, which
  is what an 8.3 name is.
* `dos/9p/v9pfat_drv.c` - **a request that crosses a 64K boundary wrote the
  second sector to the wrong address.**  The copy added to the *offset* only
  (`trans.off + i * 512`), so a request starting at `off = 0xFE00` put sector 1
  at the start of the same segment: the caller's bytes went somewhere else and
  the ones it asked for were never written.  DOS block device requests are
  allowed to cross, so the address is carried as a linear one now and split
  again per sector (a sector never straddles the boundary), with a bound check
  for an address a segment cannot name.
* `dos/common/vfat.c` - **a file in a subdirectory was opened by its bare
  basename**, which walks from the 9P *root*: a nested `a/inner.txt` either
  failed to open or - if the root had a file of that name - silently served
  that file's bytes as its content.  The entry's full path is built from the
  `parent` chain now.
* `dos/common/vnet.c` + `dos/net/vnet_drv.c` - **a completion that carried no
  frame stalled the receive path forever.**  `vnet_rx_poll()` returned 0 both
  for "nothing arrived" and for "a header-only completion", and the used entry
  is consumed either way, so the buffer was never posted again and no frame
  ever arrived after it.  The poll returns -1 for the empty case now and the
  tick re-posts.
* `dos/common/vserial.c` - `max_nr_ports` was read at config offset 8, which
  is `emerg_wr` (a write-only console-emergency register): QEMU answers 0, the
  clamp turned that into "one port", and the log was right for the wrong
  reason.  Offset 4 is the field.
* `dos/common/vgpu.c` - `RESOURCE_CREATE_BLOB` submitted 40 bytes for a 32
  byte wire struct, so the last 8 bytes on the wire were stack garbage.  Never
  taken on these rigs (no host has `RESOURCE_BLOB`), which is why nothing saw
  it.
* `dos/common/util.c` - the segment bump after a 64K wrap was `n / 16` instead
  of one segment (0x1000), which continues the copy low by the old offset.
  Latent (no caller passes more than 0x4000 in one go), fixed anyway.
* `dos/common/vinput.c` - `vinput_name(dst, 0)` underflowed to `size = 0xFFFF`
  and wrote `dst[0xFFFF]`.  A guard.

### The 9x side

* `win9x/scsi/vscsi9x.c` - **the target came from `Srb->PathId`.**  PathId is
  the *bus* (the adapter declares one, so it is 0 for every request) while
  `TargetId`/`Lun` are the target and LUN: every command went to target 0 /
  LUN 0, so a second virtio-scsi disk was invisible and its I/O was sent to the
  first one.  The file's own comment ("PathId carries the target here", "we
  scan the targets in HwInitialize") was wrong on both counts - SCSIPORT scans
  the targets it is told about itself.
* `win9x/scsi/vscsi9x.c`, `win9x/blk/vblk9x.c` - **the device extension was
  used before it was initialised**: `ext->found` is the first thing both
  `*FindAdapter` functions read, and SCSIPORT is not documented to hand over
  zeroed memory.  A stale non-zero byte would have registered the adapter with
  a garbage `vdev32_t` - a random I/O base and ring addresses written to a
  device.  Both zero the extension now, and both set
  `ConfigInfo->NeedPhysicalAddresses = TRUE`, which is the flag that tells the
  port driver we translate SRB buffers ourselves (the field is in 9x's
  `srb.h`, and it is what makes the `srb32.c` walk the documented way to do
  it).
* `win9x/rng/vrng9x.c` - **the arena was too small for the queue it sizes
  for.**  A 1024 entry legacy ring needs `region` 28676 plus a page for the
  alignment, i.e. 33284 bytes from the start of the block; 8 pages is 32768,
  so `v32_q_setup()` could never succeed and the VxD could never come up.  16
  pages now.  (It has never been seen to run - `docs/win9x-vxd-load.md` lists
  only input, gpu and 9p as having done so - and this is one reason why.)
* `win9x/net/vnet9x.c` - **`MiniportTransferData` served a single global
  "current frame".**  Two indications before a protocol drained the first one
  left the second's bytes in that buffer, so a `TransferData` for the first
  returned the wrong frame's data (and `receive_context` was ignored
  altogether).  The driver keeps four frames now and the indication's
  `MacReceiveContext` is the slot, which is the model NDIS describes.  Also
  fixed there: the header-only completion counter in `poll_receive()` could
  never fire (the loop's `>= 0` condition swallowed -3).
* `win9x/common/virtio32.c` - **a timed-out request made the next one report
  success with the wrong answer.**  `v32_submit()` did not check which
  descriptor the used entry belonged to, so after a timeout the stale entry
  was consumed as the answer to the *next* request and its response buffer was
  handed back as that request's.  The id is checked now (a mismatch is -3 and a
  once-only log), and a queue that has lost a request is marked broken so the
  later submits fail immediately instead of spinning 200M times each.  The
  full fix is a device reset after a timeout (virtio 1.0 says so explicitly);
  what is here is the honest half - *detected* failure instead of silent wrong
  data - and the log says the device needs a reset.
* `win9x/blk/vblk9x.c` - READ(6)/WRITE(6) with a length byte of 0 means 256
  blocks (SCSI-2), not "no data": the request was completed successfully with
  no transfer.  And the capacity bound `lba + count > sectors_lo` can wrap
  (LBA 0xFFFFFFFF + 1), so it is a subtraction now.
* `win9x/input/vinput9x.c` - the "one page is enough" fallback could never
  satisfy two modern queues (two 256 entry regions plus the staging offset is
  over 13K): it turned a clear "no memory" into a queue-setup failure two
  steps later.  8 pages.

### Refuted

One review reported that `v32_scsi_cmd()`/`dos/common/vscsi.c` read the
response's `status`/`response`/`sense` two bytes early (at 10/11/12 instead of
8/9/10), on the theory that `virtio_scsi_resp_cmd` has no `status_qualifier`.
It does have one - `docs/86box-virtio-bugs.md` documents the layout as
`sense_len` (le32) at 0, `residual` at 4, `status_qualifier` (le16) at 8,
`status` at 10, `response` at 11, `sense` at 12, and that page exists because
the 86Box device was the thing that got it wrong.  The code is right and the
finding is closed as wrong.

### Documented rather than changed

These findings are real but are *design* decisions to make deliberately, not
edits to slip in with a bug fix, so they are written down here:

* the DOS core's timeout path (`vq.c`, `virtio1.c`) also leaves the queue out
  of step - it already fails *loudly* (`-3` on the id check) rather than
  returning a wrong answer, so nothing is corrupted, but the only real fix is a
  queue reset, and in a 64K DOS driver that is a project (the 9x side got the
  detection half above);
* `VGPU.EXE`'s present-from-the-timer runs a blocking virtio command inside
  the `INT 08h` handler with interrupts off, and its timeout is 30 s: a device
  that never answers hangs the machine instead of dropping a frame.  The
  test's `SYNC=3` run passes, so it is a bound to tighten, not a broken path;
* the five 9x VxDs never return their `_PageAllocate` block in
  `SYS_DEVICE_EXIT` (the handle is not kept), and `asm16.asm`'s `lin_copy`
  would mis-handle a single copy that crosses a 64K boundary (no caller can
  reach it today);
* the DOS packet driver's `driver_info` (AH=1) and `get_statistics` (AH=6)
  return an **offset** in `SI` while the entry stub restores the caller's `DS`
  before the `iret` - the Crynwr spec says those calls return the driver's
  `DS:SI`.  Our own `PKTTEST` never dereferences `SI`, so the test cannot see
  it and a real client (mTCP, Trumpeter) that reads the adapter name or the
  counters would read the caller's segment.  The fix is in
  `dos/net/vnet_hdr.asm` (load the driver's `DS` for those two functions, or
  put the far pointer in `ES:DI`, which the stub does return) - and it needs a
  client that actually reads it to be worth changing, so it is written down
  rather than guessed at;
* both reviews also flagged `win9x/net/vnet9x.c`'s indication passing
  `LookaheadBufferSize == PacketSize`, i.e. telling NDIS the whole frame is the
  lookahead - which is why `MiniportTransferData` never runs in the tests and
  why the frame-ring bug above could hide for so long.  That is a deliberate
  trade (a frame fits in one buffer, so no protocol needs the rest), not a bug,
  but it is the reason the tests cannot see that path.

## 2026-12-25 (round 5): a review round - four bugs, and the bundles CI was missing

Round 4 ended with the 9x list.  This round was a *review* round: virtio-scsi
on DOS ("there does not seem to be a driver"), the two places where the code
itself says "careful here" (`ScsiPortGetPhysicalAddress()`'s Length, and the
receive indication that copies a frame and then passes the original), the 9x
display question, the rest of the drivers in `dos/` and `win9x/`, and the two
release bundles CI did not produce.  Four real bugs came out of it - one of
them a compiler-dropped store that had been printing a warning for months -
plus one documented "open bug" that was the rig, and one test that could not
have failed.

### The DOS virtio-scsi driver exists; the *directory* is what is empty

`VSCSI.SYS` is real: it is built by `tools/build_dos.sh drv` from
`dos/blk/vblk_drv.c` with `-DVSCSI_ONLY`, which is why `dos/scsi/` has no
source of its own - and why the empty directory reads like a missing driver.
Only the scan and the log tag differ between `VBLK.SYS` and `VSCSI.SYS`; the
protocol halves are `dos/common/vblk.c` and `dos/common/vscsi.c`, and the
suite covers the SCSI one end to end (`tests/run_all.sh scsi` reads a file off
a hot-plugged virtio-scsi disk through DOS's FAT driver: `VSCSI: virtio scsi
driver`, `free 3569 clusters`).  `dos/scsi/README.md` now says all of that, so
the next reader does not have to re-derive it.

What genuinely is missing on the SCSI side is the layer above: **no ASPI**
(so no pass-through for a scanner, a tape or a CD writer) and **no CD-ROM**
(`MSCDEX`, 2048 byte blocks, `IOCTL` audio).  And a review of the scan found
that the block length from `READ CAPACITY(10)` was read into `blklen` and then
**never used**: the driver is a 512 byte sector block device (DOS's block
device interface, the INT 13h hook and the BPB it hands out all say so), so a
device with another logical block length - a CD-ROM's 2048, a 4Kn disk's 4096
- was asked for n blocks and given a buffer sized for n*512.  The device would
have written the first quarter of each block and reported a residual, i.e. a
drive whose contents are silently wrong.  It is refused now, with a log line
(`VSCSI: scsi 0:0: not 512 byte blocks`), which costs 74 bytes of the 64K
segment: `VBLK.SYS` is 65 489 of 65 536, so the two debug knobs that had sat
unreferenced in the file for months (`i13_claim_reset`, `i13_force` - the
compiler's "defined but not referenced" was the only sign) were deleted to pay
for it, and three functions that were called without a prototype got one
(`bios_probe`, `i13_claim_drive`, `i13_install`).

### `ScsiPortGetPhysicalAddress()`: the Length is part of the answer

Both 9x storage miniports did this:

    phys = ScsiPortGetPhysicalAddress(DeviceExtension, Srb,
                                      Srb->DataBuffer, &len).LowPart;
    v32_scsi_cmd(v, target, 0, cdb, cdblen, phys, Srb->DataTransferLength, ...);

`len` - how far the run that was just translated reaches - was passed in and
thrown away, and the device was given the whole `DataTransferLength` from that
one address.  The DDK does not promise an SRB's data buffer is contiguous for
the whole transfer, so whenever it is not, the device writes (or reads) past
the end of the run it was told about, into whatever physical memory follows.
That is silent corruption, and a polled miniport with no completion interrupt
cannot even watch it happen.

The fix is the shape virtio wants anyway: the buffer is walked run by run and
the device is handed **one descriptor per run**, in one chain - no bounce
buffer, no copy.  `win9x/common/srb32.c` is the walk (the only place that may
call `ScsiPortGetPhysicalAddress()` now, which is what the new
`SRB-RUN-LENGTH` rule in `tools/check_pitfalls.py` enforces), and
`v32_scsi_cmd_sg()` / `v32_blk_rw_sg()` in `win9x/common/virtio32.c` take the
run list.  The chain limit went from a hard 8 to `V32_MAX_CHAIN` (40: a 64 KB
transfer whose 4 KB pages are all separate is 17 runs, plus the request and the
response).  A buffer that needs more runs than that is *refused* with a log
line rather than sent as a chain that does not cover it - it cannot be split
around, because a run boundary is not sector aligned and a read's CDB has to
stay sector aligned.  The same call on the *uncached extension* is now
`srb32_uncached_phys()`, which checks that the whole block is one run before
the page-alignment arithmetic inside it is trusted, and the miniports log
(once) when a buffer really is split, so a run on a machine says whether this
path is ever taken.

**Not verified on the machine**: the miniports still do not load on this 98
install (`docs/win9x-plan.md`), so this is compile- and link-verified with the
real DDK plus review; the DOS twin, which is what a 9x SRB is modelled on, is
what the DOS suite exercises.

### The 32-bit virtio-scsi chain had the response and the data the wrong way round

`dos/common/vscsi.c` has carried this comment since the DOS driver was
written, and `tools/check_pitfalls.py` rule 2 exists because of it:

> The chain follows the layout of spec 5.6.6.1: request, data-out, response,
> data-in.  The response is therefore the *first* device-writable buffer ...
> Getting this wrong makes the device write the response into the data buffer
> and the payload somewhere else.

The 32-bit twin, `win9x/common/virtio32.c`, queued the data **before** the
response in both directions.  For a write that is correct; for a *read* it is
exactly the failure the comment warns about - the response would land in the
first 108 bytes of the data buffer and the payload in the 108 byte response
staging area, which is an overflow of the driver's own block.  Nothing had
ever run it: the miniport does not load yet, so no test could have caught it,
and the linter's rule only looked at the DOS file.  Both are fixed: the chain
is request, data-out, response, data-in in both, and rule 2b checks the
32-bit file the same way rule 2 checks the 16-bit one.

### `dos/common/v9p.c`: the compiler dropped a store, and a length was uninitialised

The 16-bit build printed one warning that had been read as noise:

    dos/common/v9p.c(258): Warning! W302: Expression is only useful for its side effects

It was not noise.  The statement was one assignment whose right-hand side
began with `#ifdef WITH_MODERN` and ended with `#endif`:

    len =
    #ifdef WITH_MODERN
        p9_modern ? vdev1_cfg_read16(v, 0) :
    #endif
        (u16)(io_inb(...) | (io_inb(...) << 8));

and in the legacy build (no `WITH_MODERN`: `V9PTEST.EXE`, and any other legacy
build of the client) OpenWatcom 2.0 at `-os` emitted the two `io_inb` calls
and **no store into `len` at all**.  `wdis` on the object is the proof:

    call _io_inb          ; config + 0x15
    call _io_inb          ; config + 0x14
    cmp  word ptr -2[bp],26H   ; <- the *uninitialised* local against 38

What followed was `for (i = 0; i < len; i++) p9_mount[i] = ...` and
`p9_mount[len] = 0` with `len` being whatever was on the stack - a 40 byte
array indexed by up to 65535, i.e. a write anywhere in the driver's data
segment.  The modern build (`WITH_MODERN`, which is what `V9PFAT.SYS` and the
9x VxD use) *did* store it, which is why the tests passed: the bug only
existed in the build the tools use, and the mount tag is informational (the
protocol does not need it), so nothing checked the result.

The source is now two plain statements the compiler cannot take apart, both
builds' objects were disassembled again to see the store (`mov word ptr
-2[bp],...`), and `tools/check_pitfalls.py` has a new `CPP-IN-EXPRESSION` rule:
a preprocessor directive must not appear between an operator and its operand.
(That rule found exactly one other candidate, a false positive that ended with
`*/` - the check strips trailing comments now.)

### virtio_net on 9x: the indication pointed at the device's buffer

`indicate_frame()` copied the received frame into the adapter's own
`cur_frame` - and then passed the *original* `frame` pointer to
`EthFilterDprIndicateReceive()`, which `poll_receive()` releases the moment the
call returns, handing the descriptor back to the device.  So the address, the
header and the lookahead a protocol was shown all pointed at memory the device
owned again (and re-uses on the next frame of the same poll loop), and the
copy existed for nothing.  Every pointer in that call is now the copy, and the
comment says why there are two reasons for the copy rather than one.

The review also settled the question of the *other* send path, which looked
wrong too: `Vnet9xSend()` returns a final status and does **not** call
`NdisMSendComplete`, while the packet-array path completes every packet.  That
is correct, and the evidence is Microsoft's own NDIS 3.1+ protocol sample in
the 98 DDK's `NET_DDK.CAB` (`SRC/NET/NDIS3/PACKET/VXD/WRITE.C`): it calls
`NdisSend` and then, for anything that did not pend, calls *its own* completion
handler - so a miniport that completed the same packet would complete it
twice.  The reason is in the code now, next to the function, because the next
reader will ask the same question.

### The 9x display: the re-present "bug" was the rig, again

`docs/virtio-gpu.md` 5.4 has carried an open item since round 2: after the
first present, the re-present from the VMM time-out fails
(`control queue failed (2)` on `SET_SCANOUT`) while the picture stays on the
screen.  The log from that run answers it: **two `SYS_DEVICE_INIT` lines, two
`_PageAllocate` blocks, two time-out handles** - the VxD was loaded twice,
because `tests/win9x_deploy.py` registered it under `Services\VxD` *and* in
`SYSTEM.INI` `[386Enh]`.  Two instances of the driver share one virtio-gpu
function, and each sets up its own control queue: one of them presents, the
other's requests are posted to a ring the device is not looking at.  That is
the same double load round 4 found for virtio-input and the console VxD and
fixed in the deploy tool - but the GPU test was never re-run after the fix,
which is how a rig bug stayed written down as a driver bug.

Re-run with one registration (`tests/win9x_run.sh gpu vga`, 2026-12-25 round 5),
and it is clean - one `SYS_DEVICE_INIT`, one arena, one time-out handle, and the
re-present loop running without a single failure:

    VGPU9X: re-presenting every 200 cs, time-out handle C1452130
    VGPU9X: present 10 (errors 0)
    VGPU9X: present 20 (errors 0)
    VGPU9X: present 30 (errors 0)

with **no** `control queue failed` line anywhere in the log, and
`tests/win9x_gpu.sh vga` **PASS** (the host shows all eight bars: `gpu_pixels:
the host shows every bar`).  The open item of `docs/virtio-gpu.md` 5.4 is
closed: the re-present from a VMM time-out is reliable, so the stand-in for
`EndAccess` is sound.  What is still open on the display is the thing the item
was *not* about: there is no DDI, so 9x's GDI does not draw through this device
yet (`docs/virtio-gpu.md` 5.5/5.6 is the design, and the device half it plugs
into is what just passed).

### CI now produces the download bundles

`tools/make_release.sh` packs what a user actually downloads: a `tar.zst` and
a `zip` for DOS, the same two for Windows 9x, into `build/release/`, with a
`MANIFEST.txt` inside each (what it is, every file with its size and hash, the
`CONFIG.SYS` / `SYSTEM.INI` lines for that guest) and the documentation.  Two
things it is deliberate about: the file list is explicit (a `build/*` glob
would sweep up the 700 MB test image and every object file of every run), and
a missing driver fails the run instead of shipping a bundle that quietly lacks
one.  The archives are reproducible - fixed timestamps, sorted names, no
uid/gid - so building one commit twice gives byte-identical files.

`.forgejo/workflows/ci.yml` grew a `release` job that runs after `dos-tests`
and `win9x-build` (both green first: a broken build must not produce a
"release"), packs both sides and uploads them; on a tag it also attaches them
to the release through the Forgejo API.  A public runner has no closed DDK, so
the two SCSIPORT miniports are absent from *that* archive and `MANIFEST.txt`
says so - `win9x-rig.yml` (which runs on the machine that has the DDK) grew a
`pack` input that builds the complete 9x bundle.  `docs/RUNBOOK.md` has the
how-to.

### And one test that could not fail

The `sast` job was **red** on any push: `shellcheck 0.10.0` (what
debian:trixie-slim has) reports five warnings in `tests/win9x_*.sh` that older
versions did not - an unused loop variable in two `stop_guest()` functions, a
bare redirection with no command, an unused `for i`, and, in
`tests/win9x_check.sh`, a `dumple.py` dump that was assigned to `out` and never
read (the per-VxD check below it re-runs the tool and uses *that* result).  All
five are fixed; the dead assignment is gone.  A linter that fails on the tree
it is meant to check gets ignored, and then it is not a gate at all.

## 2026-12-25 (round 4): the flaky test was DOS, and the five q35 tests come back

Round 3 ended with a list, and this round is that list - the rng flake, the 9x
double init, and q35 hot-plug.  Two of the three were not where the list said
they were, which is the part worth keeping.  Three rig bugs came out of it,
all of the same shape: a test that could not have reported the thing it was
being read for.

### virtio-rng's flake was not the driver: DOS reads a character device cooked

Round 3 narrowed the flake to `vq_submit()` and asked a `DEBUG` boot to choose
between "the device never completed the request" and "the completion was read
from the wrong place".  The boot printed **neither** - and the answer is in the
three lines it did print:

    VRNG: req cmd 7          C_IFLUSH
    VRNG: req cmd 5          C_NDREAD
    VRNG: req cmd 8          C_OUTPUT   -> our driver: E_CMD (0x03)

    (the screen: "Error reading from device VRNG$: unknown command given to
     driver" and FreeDOS's "(A)bort, (I)gnore, (R)etry, (F)ail?"; the CPU,
sampled twice, in `INT 16h`)

That sequence is FreeDOS's `handle_break()` (`kernel/break.c`), reached from
`read_char_sft_dev()` (`kernel/chario.c`) when the byte it has just read from
the device is 0x03 (`^C`): `con_flush()` is cmd 7, `cooked_write()`'s
`check_handle_break()` is cmd 5, and the `"^C\r\n"` it echoes goes *to the
input device* (`sft_out == -1`), which an entropy source rightly refuses.  The
other half of the same fact: `cooked_read()` stops at 0x1A (`^Z`), so a read
of 32 bytes came back with 5, or 11, or 25 of them.

Neither byte has anything to do with virtio.  A character device read through
`INT 21h` is *cooked* by default: DOS reads it one byte at a time and
interprets what comes back, and this stream is random - so one boot in three
one of the two landed inside 32 bytes.  The device had completed every request
it was given, every time.

The fix is in the test tool, where the mistake was: `RNGTEST` puts the handle
into binary (raw) mode first (`INT 21h AH=44h AL=1`, bit 5 = `SFT_FBINARY`),
so DOS issues one `C_INPUT` for the whole request and copies the bytes out
unexamined.  **10 boots out of 10 pass** (3 of 6 before), and a read is now one
device round trip instead of 32 - the "one round trip per byte" note this file
used to carry as if it were a property of the device is gone for a second
reason.  The two real defects round 3 fixed on the way (`xfer_room()`, and the
64K segment wrap) stay fixed, and the `DEBUG2` traces stay in the driver.

### q35: the five hot-plugged tests are back in the matrix

Round 3 wrote down "the device is there, the guest cannot reach it yet" and
blamed a secondary bus the firmware never programmed.  There were two
blockers, and that was the second one:

1. **A function behind a PCIe port is modern-only by default.**  QEMU defaults
   `disable-legacy` to `auto`, and for a device behind a PCIe root port that
   means *no* legacy 0.9.5 interface at all: `info pci` shows `1af4:1042`
   (virtio-blk, modern) where the DOS drivers know `1af4:1001`.  The rig now
   asks for the function the driver implements (`"disable-legacy":"off"` on
   every hot-plug `device_add`) - exactly as the 9p rig already has to ask for
   `virtio-9p-pci-non-transitional` the other way round.

2. **The port's I/O window is empty.**  Measured with `info pci` ten seconds
   into a *boot* (not at machine reset, which is what round 3 read): SeaBIOS
   **does** give an empty root port a bus number - `secondary bus 1`,
   `subordinate bus 1` for the first port, `2`/`2` for the second - so round
   3's "leaves an empty root port's secondary bus unprogrammed" is wrong.  What
   it leaves at zero is the **I/O window**, because nothing was behind the port
   when it ran, and a legacy virtio function is an *I/O BAR* device: every
   access reads 0xFFFF (the first symptom is the driver's own
   `virtio: queue 0 too large (65535)`).

   The DOS scan programs that window itself now - the "firmware didn't, so we
   do" half, applied to the bridge instead of to a BAR:
   `pci_program_bridges()` in `dos/common/pci16.c`, called from `vdev_scan()`
   before the bus sweep.  It sweeps the machine for bridges, gives a bus number
   to any whose secondary is still 0 (nothing the firmware already programmed is
   touched), and opens the I/O window of a port that cannot already reach where
   `pci_assign_io_bar()` is about to put the BAR.  The base is derived from the
   *bus number* (`pci_bus_io_base()`: bus 1 -> 0x2000, bus 2 -> 0x3000,
   ...), because two ports that both opened a window at 0x2000 would shadow each
   other in the one flat I/O space, and an address derived from the bus can be
   computed again by the caller without remembering anything - which is exactly
   what `vdev_scan()` does when it places an unassigned BAR.

    MACHINE=q35 ALLOW_HOTPLUG=1 tests/run_all.sh  ->  18 passed, 0 failed
    tests/run_all.sh                              ->  18 passed, 0 failed

   ...and the skip list is gone from `tests/run_all.sh`.  The alternative (a
   rig that asks QEMU for the window instead: `pcie-root-port,...,io-reserve=`)
   is written down in `docs/RUNBOOK.md` §2 for a guest that should not program
   it.

The cost is real and belongs here: **VBLK.SYS is now 65421 bytes of its 65536**,
so this feature and the next one cannot both fit.  The first version of the
bridge pass was 1.3 KB and pushed VBLK through the ceiling; the second is 724
bytes (a 32-byte bus bitmap instead of 256, dword writes for the register pairs,
no per-bridge log line).  `tools/check_pitfalls.py` gates the 64K line, and the
DOS driver segment is now the binding constraint on this pack's TODO list.

### 9x: the double `SYS_DEVICE_INIT` was the rig - but not the cause of the events

`tests/win9x_input.sh mouse` with **one** registration (`--vxd-deploy` no
longer also writes the `[386Enh]` line; `--vxd-deploy-ini` puts it back for the
load experiments) gives exactly one `SYS_DEVICE_INIT`, one arena, one posted
buffer and one poll time-out - so round 3's reading was right: 98 loads a VxD
named in both places **twice**.  (The drivers already refuse a second init -
all five have `if (started) return 0` - but that flag is per *instance*, so it
cannot help when the loader really does load the file twice; removing the
second registration is the fix.)

The events still do not arrive (`used_idx 0000` on every poll), so the double
init was not the cause of "no events arrived" either.  What the re-run did
establish is where the problem is *not*: the VxD comes up cleanly (one init,
`arena 00FC0000`, the modern capability windows, `device name "QEMU Virtio
Mouse"`, `event buffer posted`, `result ok=1`), and QEMU **accepts every
injected event** (`input events ['rel:x=5', 'rel:y=5'] -> {"return": {}}`).  So
the event leaves the host, is accepted, and never reaches the virtqueue: the
next thing to look at is QEMU's own input routing (which `QemuInputHandlerState`
is active/bound for a `input-send-event` with no `device`), not the driver and
not the transport.

The tool that decides it is QEMU's own view of the device - `x-query-virtio`
(to find the QOM path) then `x-query-virtio-queue-status` with `queue: 0`, which
reports `vring-desc`/`vring-avail`/`vring-used`, `last-avail-idx` and
`used-idx`, and so separates "the guest never posted a buffer" from "the buffer
is posted and no event was delivered into it".  A first attempt at that probe
came back with the device untouched (`started: false`, every index 0) - and that
was the probe's fault, not the driver's: booting the machine by hand *after* a
test leaves Windows 98 at a **ScanDisk** prompt ("ScanDisk cannot read from the
last cluster on drive C ... LBA"), because the rig shuts the guest down with
keystrokes rather than a clean power-off.  A manual probe has to
`--restore-base`, deploy, and take the same two boots the test takes (or answer
that prompt); the test itself restores the image every run and is immune.

One thing that run also exposed is that the rig was hiding the question:
`win9x_input.sh` sent the events with `> /dev/null`, so QEMU's reply - the only
thing that says whether an event left the host at all - was discarded.  That is
the same class of bug as the DOS harness's swallowed `device_add` error, and it
is fixed the same way: `input_event()` reads the reply and prints
`INPUT EVENT REJECTED`, and the test's verdict separates a rig failure from a
driver one.

### The rig bugs: three tests that could not report what they were read for

* **`tools/build_dos.sh all` never built `VNET.SYS`, `PKTTEST.EXE` or
  `V9PFAT.SYS`.**  `tests/run_all.sh` builds with `all`, so the `pkt` test ran a
  `VNET.SYS` from three days earlier - and a change to the net driver could not
  have shown up in it.  It did not, on q35: the stale image placed its BAR at
  0x2000 (outside the port's new window at 0x3000) and `pkt` failed for a
  reason that no longer existed.  All three are in `all` now, and the subcommand
  list is the check - a test whose artefact is missing from `all` is a test that
  cannot say anything.
* **the swallowed input-event reply** (above).
* **the VxD registered twice** (above).

### What was fixed in the tree this round

* `dos/tools/rngtest.c`: binary (raw) mode before the read, with the reason.
* `dos/common/pci16.c`: `pci_program_bridges()`, `pci_bus_io_base()`,
  `br_io_window()` - bus numbers and I/O windows for a bridge the firmware left.
* `dos/common/vdev.c`: the scan calls it first and places an unassigned BAR
  inside the window of the bus the device is on.
* `tests/dos_harness.py`: `"disable-legacy":"off"` on every hot-plug
  `device_add` (blk, scsi, net), with the reason next to the root ports.
* `tests/run_all.sh`: the q35 skip list is gone - the matrix runs the whole
  suite on both machines.
* `tools/build_dos.sh`: `all` builds VNET.SYS, PKTTEST.EXE and V9PFAT.SYS.
* `tests/win9x_deploy.py`: `--vxd-deploy` is registry-only (`--vxd-deploy-ini`
  for the other path), and `--input-event` reads QEMU's reply.
* `tests/win9x_input.sh`: the injection is not thrown away, and the verdict
  distinguishes a rig failure from a driver one.

### Open, in the order they are worth doing

1. **9x virtio-input's events** - now known to leave the host and be accepted by
   QEMU, so it is input routing rather than the driver
   (`x-query-virtio-queue-status` on a live VM); `tests/win9x_console.sh` has
   the same shape to re-run;
2. **virtio-serial / virtio-console on DOS** - one transport direction is
   verified (guest -> host); host -> guest is not, and the boot does not reach
   AUTOEXEC after the driver's init;
3. **98's PCI enumeration** (`HKLM\Enum` has no PCI branch) - the wall under
   the storage miniports, the net adapter bring-up and the 9x drive letter;
4. **virtio-net's 9x adapter bring-up** after `NdisMRegisterMiniport`;
5. the GPU's re-present from the VMM time-out and then the DDI
   (`docs/virtio-gpu.md` §5.4, §5.5);
6. **the DOS driver segment** - `VBLK.SYS` has 115 bytes of headroom, so the
   next DOS-side feature needs something removed or a 64K plan.

## 2026-12-25 (round 3): an audit - two chipsets for DOS, two 9x re-runs, and a rig bug that hid behind a silent success

A round of *checking* rather than building: the tree re-measured against its
own documentation, and the two 9x tests the previous round left as "worth
re-running" actually re-run.  Three things came out of it, one of them a real
finding about the 9x drivers.

### DOS: the suite on pc, and now on q35

    tests/run_all.sh                      -> === 18 passed, 0 failed ===
    MACHINE=q35 tests/run_all.sh          -> === 13 passed, 0 failed, 5 skipped ===

The second line is new: the whole point of the pack is a *modern* chipset
(q35 has no IDE, no ISA DMA, no PIIX4, PIRQ routing often unprogrammed), and
until today the suite had only ever run on `-M pc`.  The harness has had
`--machine` all along; `tests/run_all.sh` simply never passed it.  It does now
(`MACHINE=`, with `--machine` underneath), and CI runs both.

What q35 says, per test: `probe` (`RESULT blk=1 scsi=1 rng=1` over a *legacy*
virtio-blk and virtio-scsi and a legacy rng - so the classic 0.9.5 transport,
BAR assignment included, works on ICH9), `rng`, `v9p`, `flat`, `vfat`, `9pfat`
(the host directory as a drive letter), `input`, `mouse`, `e820`, `gpu` and
`gpu_sync` (both with the host-screenshot check) - all **PASS** on q35,
byte for byte identical to the pc run.  That is the q35 claim the roadmap has
been making since 2026-12-22, now with a test behind it.

The five that are **skipped** are exactly the ones whose device is
*hot-plugged*: `blk`, `scsi`, `i13`, `pkt`, `vnet`.  They fail on q35 for a rig
reason, not a driver one:

* a virtio disk must not be attached when the machine starts (SeaBIOS claims
  every virtio-blk it finds, and our driver's reset then kills the BIOS's
  queue - `STATUS.md`'s open issue 2), so those tests attach the device over
  QMP after the firmware is done;
* on q35 there is no `pci.0`, and `device_add` onto `pcie.0` is **refused**:
  `Bus 'pcie.0' does not support hotplugging`.  The device has to go behind a
  `pcie-root-port`, which must exist *before* the firmware runs (firmware is
  what gives a bridge its bus numbers) - and even then the device lands on
  bus 1 behind a port whose secondary bus this firmware leaves unprogrammed
  when nothing was behind it at boot, so the DOS PCI scan does not reach it
  and the driver honestly reports `0 virtio function(s)`;

* and the reason that looked like a driver bug for an hour: **QMP rejects a
  `device_add` with an `{"error": ...}` object and does not raise**, and the
  harness printed `hotplugged virtio-blk` regardless.  So the guest said "no
  device" while no device had ever been added.  This is the same class of bug
  the deploy rig already fixed once ("QEMU's `Failed to get write lock` used to
  be reported as success"), and it is fixed the same way: `hotplugged()` reads
  the reply and prints `HOTPLUG FAILED for <device>: <the reason>`.

Both halves are in the tree now: `tests/dos_harness.py` creates the two root
ports on q35 and checks every `device_add` reply, and `tests/run_all.sh` skips
the five hot-plug tests on any machine but `pc` (`ALLOW_HOTPLUG=1` overrides,
for when the rig learns to program the port).  The state of that work is one
sentence: **the device is there, the guest cannot reach it yet.**

### The flaky test the audit found: virtio-rng on DOS

The `18 passed` above was partly luck.  `tests/run_all.sh rng` was run ten
times on its own and **failed about one time in three**, in two shapes:

    RNGDATA FA8E62871A
    RNGTEST: read 5 of 32 bytes
    RNGRESULT ok=0

and a run where the guest stops right after `RNGTEST: open ok, handle 5` and
never reports at all (the read never completes).  Bytes returned so far: 5, 11,
32.  So `VRNG.SYS` is *not* reliable, and it had been marked done since
2026-12-22 because the suite only ever ran it once per round - which is exactly
the kind of thing a test that is run once cannot say.

Two real defects came out of chasing it, both now fixed in `dos/common/vrng.c`
(and both worth having regardless of the flake):

* **every 32-byte entropy read was 32 one-byte device requests.**  `rng_read()`
  asked `xfer_chunk()` for its piece size, and `xfer_chunk()` rounds down to
  whole 512-byte sectors - so a 32-byte request became 0, and the caller's
  "cannot describe it" fallback turned it into one byte per request.  That is
  the "one virtio round trip per byte" note this file used to carry as if it
  were a property of the device.  `xfer_room()` (new, `dos/common/util.c`) has
  the same 64K/1M/cap limits without the sector rounding, and the disk callers
  keep `xfer_chunk()`.
* **a 64K segment wrap moved the offset but not the segment.**  `seg:0xFFFB` is
  followed by `(seg + 0x1000):0x0000`, not by `seg:0x0000`; a static array
  whose link put it across that line was therefore half-described by a physical
  address that is not where its bytes are.  `rng_read()` now moves the segment
  with the offset.

Neither fixed the flake, which narrows it down usefully: the remaining suspect
is the *device round trip* itself (`vq_submit()` returns -2 on
`IO_TIMEOUT_MS`), and one `DEBUG` run of `vrng.sys` decides between "the device
never completed the request" (the driver will print
`virtio: request timeout on queue 0`) and "the completion was read from the
wrong place".  Until then the honest row for virtio-rng on DOS is *works, not
reliably* - see the open list at the end of this section.

### 9x: the two re-runs, and the double init

`tests/win9x_input.sh mouse` and `tests/win9x_console.sh`, the two tests round 2
left un-re-run, both came back **PARTIAL** - and both for the same reason,
which is new:

    VINPUT9X: SYS_DEVICE_INIT
    VINPUT9X: at 00:04.00 io 0000 arena 00FC0000
    ...
    VINPUT9X: event buffer posted, polling every 2 cs, time-out handle C146FBD0
    VINPUT9X: result ok=1
    VINPUT9X: SYS_DEVICE_INIT              <- the driver starts a *second* time
    VINPUT9X: at 00:04.00 io 0000 arena 00FA0000
    ...
    === PARTIAL: the device came up, no events arrived ===

    VSCON9X: physical address 00FA0000, page table entry 00FA0207 (the page table agrees)
    VSCON9X: queues ready, rx buffer at 00FB0220 / greeting sent / result ok=1
    VSCON9X: SYS_DEVICE_INIT              <- again
    VSCON9X: arena lin CB5C7000 phys 00F80000 / greeting sent / result ok=1
    === PARTIAL: the VxD ran, the PING round trip did not answer ===

So the `_PageAllocate` bug of round 2 is really gone (the physical address is
verified against the page table, and the GPU and 9P drivers prove the same
mechanism on the same machine), the transport comes up, the queues are built -
and then a **second instance of the same VxD initialises, resets the device and
posts its own buffers**, so the instance that owns the poll time-out is reading
a queue the device no longer writes to.  That is one explanation for both
"no events arrived" and "PING never answered", and it is the rig's doing, not
the driver's: `tests/win9x_deploy.py --vxd-deploy` registers the filename in
the hive (`Services\VxD\<name>` = `StaticVxD`) *and* in `SYSTEM.INI`'s
`[386Enh]` `device=` line, deliberately ("belt and braces", written when the
loader was still refusing everything).  With two registration paths both live,
9x loads the driver twice.

The next run is therefore one boot with one registration; if the events arrive,
the belt-and-braces has to go from `--vxd-deploy` (or the driver has to refuse
a second `SYS_DEVICE_INIT`, which is worth having anyway - a static VxD can be
asked to init twice by a careless install).

### What was fixed in the tree this round

* `tests/run_all.sh`: `MACHINE=` (the q35 matrix), the skip list above, and the
  summary line says how many were skipped.
* `tests/dos_harness.py`: `pcie-root-port` for hot-plug on q35, `bus=` on every
  `device_add` (it defaulted before), and `hotplugged()` so a refused hot-plug
  cannot be mistaken for a driver failure.
* `tools/check_docs.py` (new): the docs name files constantly, so it checks
  that every `docs/`/`dos/`/`win9x/`/`tests/`/`tools/` path a page names exists,
  and that no page in `docs/` has fallen out of the README's Docs table;
  `tools/sast.sh` runs it in CI.
* `.forgejo/workflows/ci.yml`: the DOS suite on a `pc`/`q35` matrix.
* `.forgejo/workflows/win9x-rig.yml` (new): the six 9x runtime tests as a
  dispatch-only job on a self-hosted runner that has the machine image - the
  reason they were out of CI was the 700 MB lfs image and two TCG boots per
  test, which is a property of the runner, not of the tests.
* docs: `docs/ROADMAP.md` (a revision behind: tier 0 listed the INT 13h hook
  and the rng driver as open), `docs/repo-audit.md` (a fresh audit pass),
  `docs/win9x-plan.md` and `docs/win9x-vxd-load.md` (both still said the loader
  "still refuses every file"), the README's layout/CI sections, and the
  RUNBOOK's q35 note.

### Open, in the order they are worth doing

1. **virtio-rng's intermittent request failure on DOS** - the one *verified*
   driver that is not reliable (about one run in three), and it is the pack's
   only flaky test; the DEBUG run described above is the next 20 minutes of
   work, and CI on a `pc`/`q35` matrix will report it every time until it is
   fixed;
2. **the 9x double `SYS_DEVICE_INIT`** - one boot with one registration decides
   input *and* console; the driver should also refuse a second init;
3. **q35 hot-plug** - either the DOS PCI scan learns to program a bridge's
   secondary bus (the pack's philosophy is exactly "the firmware didn't, so we
   do"), or the harness pre-programs the root port; until then five tests are
   skipped there;
4. **98's PCI enumeration** (`HKLM\Enum` has no PCI branch) - still the wall
   under the storage miniports and the 9x drive letter;
5. **virtio-net's adapter bring-up** after `NdisMRegisterMiniport`;
6. the GPU's re-present from the VMM time-out (`docs/virtio-gpu.md` §5.4).

## 2026-12-25 (round 2): virtio-gpu and virtio-9p on Windows 98, and the two bugs in the layer both sit on

Two devices reached Windows 98 in this round: the display (`VGPU9X.VXD`) and
the host directory (`V9P9X.VXD`, the *DOS* code compiled a second time).  Both
run on the machine, and both were blocked by the same two bugs - neither of
them in the drivers.

### The two bugs in the 9x device layer (they were not driver bugs)

**1. The PCI scan only looked at the devices it already knew.**
`v32_scan()` keeps a list of "the types this tree drives" and skips everything
else, and the list had been written when the tree had five devices: virtio-gpu
and virtio-9p were added to `type_from()` and never to the list.  Both drivers
therefore brought up an empty device list - *"no virtio-gpu device on the PCI
bus (devices seen: 0)"*, with the device in QEMU's command line - and the
failure was silent rather than loud.  The list is `VTYPE_DRIVEN()` in
`win9x/inc/v9x32.h` now, next to the `VTYPE_*` definitions, so the next device
is added in the place a reader looks first.

**2. Every address handed to a device was wrong.**
`_PageAllocate`, asked for a page-locked, physically contiguous block, returns
the *linear* address and writes the *physical* one through its `PhysAddr`
argument - and it only fills that argument in for the flag combinations it
likes.  The 9x drivers read the 0 it came back with as "the linear address is
the physical one" (a note in `vinput9x` said so) and passed addresses like
`0xCB739200` to a machine with 128 MB of RAM, so the device was being told to
read descriptors and write events into memory that does not exist.  What that
looks like is a *timeout*:

    VGPU9X: control queue failed (2) on command 0x0100      (get_display_info)

and it is the same bug behind the 2026-12-23 note about virtio-input, "the
device came up, no events arrived".

The recipe was in the DDK all along - its own DMA driver allocates
device-reachable memory with `_PageAllocate(pages, PG_SYS, 0, align, 0,
maxPhys, &phys, PageUseAlign|PageContig|PageFixed)` and *reads the physical
address back* (`BASE/SAMPLES/VDMAD/VDMAD.ASM`, `RB_Alloc_Buffer`; the 95 DDK
is in this box, so it was read rather than remembered).  Passing `PageUseAlign`
with a non-zero alignment is what makes this VMM report the address at all.

`win9x/common/vxdmem.c` is now the one place that knows this: it tries the
DDK's flag combinations in order, logs each attempt (linear and physical), gives
a block back if VMM did not say where it is, and hands the winner to the driver.
The address is then *checked* by `v32_phys_claim()` in
`win9x/common/virtio32.c` - page aligned, non-zero, inside the 2 GB a 9x machine
can have, and agreeing with the page table entry for the block's first page
(`_CopyPageTable`, VMM service 97, wrapped in `win9x/common/vmmsvc.asm`).  A
disagreement is printed; the device is the judge.

One dead end is worth recording, because it cost a boot: verifying the address
by mapping it back with `_MapPhysToLinear` does **not** work.  That service maps
memory-mapped I/O and ROM (every use in the DDK's samples is `0xA0000`,
`0xC0000`, `0x472` - adapter memory and BIOS), and mapping a RAM page back did
not show the bytes the CPU had written, so the driver refused to run with a
perfectly good block.

All five VxDs that hand out device memory use it now (input, console, rng, GPU,
9P); the storage miniports are untouched, because SCSIPORT hands them memory
that is already flat.

### virtio-gpu on 9x (`VGPU9X.VXD`)

`win9x/gpu/vgpu9x.c` over `win9x/common/vgpu32.c` - the 32-bit sibling of
`dos/common/vgpu.c`, sharing the protocol and the state through
`dos/inc/vgpu_wire.h`.  It finds the device, brings the modern (virtio 1.0)
transport up, probes the pixel format the device accepts, takes a page-locked
block and attaches a page-aligned framebuffer out of it as a 2D resource's
backing, sets scanout 0, draws eight colour bars and presents them - and
prints, for each bar, where it is and what colour it should be.  The
re-present is repeated from a VMM time-out (every 2 s, for five minutes)
because 9x's own VGA driver keeps taking the display back; `EndAccess` will be
the real moment, and this is the first half of that work.

`tests/win9x_gpu.sh vga` proves it the way the DOS test is proved: COM1 for the
guest's claims, a QMP screendump for the host's pixels, and
`tests/gpu_pixels.py` compares the two - the same checker, on a second guest.
The machine runs `-vga none -device virtio-vga`, so the screenshot *is* scanout
0 and a screenshot of the wrong size fails on its own.  **It passes**
(2026-12-25 01:21):

    VGPU9X: resource 1 640x480 backed by 00D22000
    VGPU9X: drew 8 bars, presenting
    VGPU9X: result ok=1
    === PASS: the host shows the bars the 98 guest drew ===
    bar 0 at (40,120): (0,0,0) ok ... bar 7 at (600,120): (255,255,255) ok

One thing in that run is *not* finished and is written down rather than left as
a surprise: after the first present the re-present from the VMM time-out starts
failing (`control queue failed (2)` on `SET_SCANOUT`) while the picture stays on
the screen.  The test depends on the first present (its window is five minutes
wide) and the real driver will present from `EndAccess`, i.e. from a thread
rather than from a time-out - but the loop is not yet the reliable "keep it on
scanout 0" it is meant to be (`docs/virtio-gpu.md` §5.4).

### virtio-9p on 9x (`V9P9X.VXD`) - one copy of the host-directory code

The interesting part is that there is no 9x 9P client and no 9x FAT synthesis.
`dos/common/{v9p.c,vfs.c,vfat.c}` are compiled a *second* time, with
`win9x/inc/v9p32compat.h` force-included: it maps the DOS transport names onto
the 9x core (`vdev_setup`/`vq_submit` -> `v32_setup`/`v32_submit`),
`OWN_PHYS()` onto a function over the driver's page-locked block, and the
`dbg_*` loggers onto `v9x_log`.  A bug fixed in one guest is fixed in both, and
the bring-up lines are the same lines (`docs/dos-9p.md` §8 has the table).

The one edit the shared file needed is the message buffers: they are memory the
*device* reads and writes, so on 9x the driver takes them out of its block and
hands them in (`v9p_set_buffers()`), where DOS uses the client's own arrays in
its single segment.  Everything else - the 64-bit readdir cookie, the FAT
geometry, the long names - is the same code.

`tests/win9x_9p.sh` boots 98 with `-virtfs` on the same share the DOS tests
use, and checks the file-level path (mount, list, read by name) *and* the
volume (boot record, FAT chains, root directory with the VFAT long name, a
file's data through both routes), ending with the DOS tool's own
`V9PATRESULT` line.  **It passes** (2026-12-25 01:44):

    V9P: Rversion msize 4096 version 9P2000.L
    vfat: 7 entries, 7 clusters used of 4085, volume 16405 sectors (16 per FAT)
    V9P9X: root: LFN "hello.txt" as HELLO.TXT type 20 size 30 clu 5
    V9P9X: data of hello.txt at lba 77: hello from the host 9p share
    V9P9X: file hello.txt (30 bytes): hello from the host 9p share
    V9PATRESULT mount=1 build=1 bpb=1 fat=1 dir=1 data=1 lfn=1
    === PASS: Windows 98 mounted the host directory and read the volume ===

The `V9P:` and `vfat:` lines are the DOS files' own, printed through the 9x
logger - that is what compiling the same source for a second guest buys.
`docs/dos-9p.md` §8 has the whole picture, including the drive letter.

### What is open on the 9x side

* **the drive letter** (`docs/dos-9p.md` §8): the volume is proved, but 98
  reaches a volume through `IOS` and a port driver bound to a *device
  instance*, and this install enumerates no PCI function at all - so the
  miniport that is already in `IOSUBSYS` is never loaded and the 9P volume has
  nothing to be mounted on.  Three routes are written down, cheapest first
  (the DOS block driver in `CONFIG.SYS`; a root-enumerated device node; an IFS
  driver).
* **GDI** (`docs/virtio-gpu.md` §5.5): the display device works; the DDI is
  what turns it into a desktop, and the command layer already has everything it
  needs (including the cursor commands).
* **virtio-input and virtio-console on 9x should now work** - they were hit by
  bug 2 as well - and both tests are worth re-running: `tests/win9x_input.sh`
  (its events never arrived before) and `tests/win9x_console.sh`.  Neither is
  re-verified in this round, so neither is claimed.

## 2026-12-25: virtio-gpu for DOS (a VBE provider that presents), and the timer that had to learn to tail-jump

virtio-gpu is the display device both guests were missing.  The DOS half is
written and verified end to end; the design for the 3D half and for the 9x side
is in `docs/virtio-gpu.md` (the file every `vgpu.c` comment points at), and this
section is the measurement: what runs, what it took, and what is deliberately
still open.

### What it is

`VGPU.EXE` (`dos/gpu/vgpu_tsr.c` + `dos/gpu/vgpu_int.asm`, core
`dos/common/vgpu.c`) is a resident **VBE provider**: it takes `INT 10h` over and
answers it the way a VGA BIOS's VESA implementation would, so an ordinary DOS
program gets a framebuffer without knowing anything about virtio.  The device
is modern-only, so this reuses the virtio 1.0 transport (`virtio1.c`) and the
unreal-mode window (`flat16.asm`) that virtio-input forced into the tree; the
pixels go through a 64 KB **banked window** (`4F05`) into a **shadow** in guest
RAM above 1 MB, which is what `RESOURCE_ATTACH_BACKING` points the device at,
and a present is `TRANSFER_TO_HOST_2D` + `RESOURCE_FLUSH`.

    tests/run_all.sh e820   -> E820RESULT method=3 entries=0 best=00100000+00F00000 top=01000000
    tests/run_all.sh gpu    -> GPURESULT vbe=1 modes=5 info=1 set=1 draw=1 present=1 shadow=1 dev=1
                               + the host's screenshot shows all 8 bars
    tests/run_all.sh gpu_sync -> the same, presented by the driver's own timer
                               (the program presents *nothing*)
    tests/run_all.sh flat   -> FLATRESULT ok=1 phys=1 rw=1 (now with bulk copies)

Modes are `0x140`-`0x144` (640x480, 800x600, 1024x768, 1280x1024, 1600x1200),
all 32bpp and all in VBE's *vendor* range - the standard `0x110`-`0x11F` numbers
are the 15/16/24bpp modes, and claiming `0x118` for a 32bpp mode would be a lie
in the one place a program looks first.  The masks, the stride and the LFB
address in a mode info come out of the *negotiated* pixel format, which is
probed at start-up (`VGPU: pixel format 2 (32bpp, red@16 green@8 blue@0)`), not
assumed - the host takes the first of five 32-bit layouts that it accepts.

### The two-sided proof

A display driver cannot be tested from inside its guest: the pixels have left
the machine.  So the guest prints, for every colour bar it drew, *where it is
and what colour it should be* (`GPUBAR 1 150,150 255 0 0`), the harness takes a
`screendump` at the end of the run, and `tests/gpu_pixels.py` compares the two.
That single check covers the whole chain - the window copy, the shadow, the
transfer, the flush and the scanout - and a screenshot whose *size* is not the
mode the guest set fails on its own.  `tests/run_all.sh gpu` additionally reads
the drawn pixels back out of the shadow memory (the guest's own half of the
proof) and both tests check the driver's counters and the 4FF1 state block.

Two real bugs were found in that checker while writing it:

* **QEMU's `screendump` writes a binary PPM (`P6`), not a PNG**, whatever the
  file is called - the first version only worked because Pillow sniffs content
  rather than the file name.  The checker now decodes what is there by itself
  (`P6`/`P5` and PNG); the Pillow dependency is gone, which also matters because
  the CI image has no Pillow and a test that silently skips itself when a
  package is missing is not a test.
* a PPM's size is the *display's*, so the mode the guest set is part of the
  check rather than a comment.

### The bug this round turned on: the timer hook

`SYNC=<n>` presents from the timer tick, which is what a program that has never
heard of the driver's own `4FF0` relies on (VBE has no present call at all).
The first version presented the picture perfectly on its own screen and broke
the machine: the boot stopped dead a second after `VGPU: installed`, and with
`-no-reboot` QEMU exited, i.e. the guest had reset.

What it actually was, in three steps, each measured rather than guessed:

1. `-d int,cpu_reset` showed **an endless `#DB`** (`check_exception new 0x1`) -
   a debug exception the guest could not dispatch, i.e. a corrupted interrupt
   frame; sampling the CPU over the QEMU monitor put it in the BIOS's own
   interrupt trampolines with a stack that was nobody's.
2. The usual DOS TSR idiom is `pushf` / `call far [old08]`, so the previous
   handler's `IRET` returns to us.  On FreeDOS the vector at install time is the
   *kernel's* own IRQ entry (`0070:000F` here) - written to be **entered by the
   hardware**: it switches to a stack of its own and returns to the interrupted
   code itself.  A call into it never comes back on the frame the caller
   expects.  (The kernel's handler was disassembled and the frame it returned
   through was not the one it was handed - which is why *nothing* the tick did
   mattered: with the work disabled entirely the machine still wedged.)
3. The version that works does its own work **first** - on the driver's own
   stack, with interrupts off, every register pushed onto the *interrupted*
   stack - and then `jmp far` to the previous handler, which finds the frame
   exactly as the CPU left it, does the clock, sends the EOI and `IRET`s to
   whatever was interrupted.  A `jmp` needs nothing of the previous handler; a
   `call` needs it to be a well-behaved subroutine, and this one is not.  The
   cost (the EOI is sent after our copy) is why the work is bounded and why
   `SYNC=` is a divider rather than "every tick".

`tools/check_pitfalls.py` grew a rule from it (`IRQ-CHAIN-CALL`: a saved
*interrupt vector* - a name with `old` in it - must not be `call far`'d), with
the packet driver's `call far [cs:_up_target]` named as the thing that is *not*
this (a client upcall ends in a `RETF` by contract).

### The framebuffer's memory, and the firmware that has no E820

A 2D resource's backing has to be contiguous, page aligned and above 1 MB, and
DOS has no call that hands out extended memory *with an address* - so the driver
reads the firmware's own map.  On this rig (QEMU 10 + SeaBIOS + FreeDOS 1.3):

* `INT 15h AX=E820h` **sets the carry on its first call**, for both the 24-byte
  and the 20-byte entry size - which is how a firmware says "I have no E820";
* `INT 15h AX=E801h` answers immediately (`1-16 MB 15360 KB, above 16 MB
  254 KB`), so the driver takes the top of that block, 4 KB aligned down
  (`framebuffer at 00C00000 (4096 KB) from map method 3`);
* which of the three attempts answered is *in the log*, because "the firmware
  has no usable memory above 1 MB" and "my map reader is broken" are very
  different statements; and `E820TEST.EXE` (`tests/run_all.sh e820`) answers
  the same question on any machine with no display driver in the way;
* the block is proven before use: a pattern written, read back at both ends,
  and read back after a partial overwrite (which also catches an A20 gate that
  is off).

The 4 MB default is what makes `0x143`/`0x144` "too big" on this rig, and the
log says so per mode rather than refusing them silently.

### Tests, rig and CI

* `tests/run_all.sh` gained `e820` (the memory map), `gpu` (the whole 2D path
  with an ordinary VBE program driving it) and `gpu_sync` (the same picture
  presented by the driver's own timer), and `flat` now covers the bulk
  `flat_copy`/`flat_fill` a framebuffer move uses (256 KB filled, copied,
  checked at both ends and with an odd-length tail).
* `tests/dos_harness.py --role gpu` is `virtio-vga` with `-vga none` - one
  device that is both the console DOS boots on and the display our driver takes
  over, and the machine's *only* display, so the screenshot is our scanout and
  nothing else (`--role gpu=pci` for a guest that should have no VGA at all).
* **`--run` may now be several commands, one per line**, and the tests that use
  it end with `SEROUT.EXE E2E-DONE`.  A run ends when a `DONE` line appears on
  COM1 - which is fine for the tests that use an `@e2e_*.txt` AUTOEXEC and
  useless for the ones that use `--run`, whose programs print their result on
  COM1 and finish while the harness waits out its whole timeout.  Six tests
  (probe, e820, vnet, vfat, v9p, input) now stop when the guest is done, which
  takes minutes off a suite run instead of a couple of seconds per test.
* `.forgejo/workflows/ci.yml` lists the new tests and uploads the screendumps
  on failure (they are `build/*.png`, which the artifact step already takes).

### What is deliberately still open

* **A 3D front end.**  The device half is written and unused: the capset probe,
  `CTX_CREATE`, `RESOURCE_CREATE_3D`, `SUBMIT_3D` (fenced, so a submission is
  complete when the call returns) and the blob commands are all in
  `dos/common/vgpu.c`, and the engine chosen is recorded in the state block
  (`4FF1`).  Nothing creates a context, and nothing can: the rigs this pack runs
  on have no 3D device at all (`capsets=0 (none: this host has no 3D device)`),
  so `capsets` is reported and that is the honest end of it.  The first step for
  whoever picks it up is a `virtio-gpu-gl` device in the harness (one line of
  `-device`), which makes the existing probe print what a context *could*
  speak.  `docs/virtio-gpu.md` §4.1 names the three front ends (virgl,
  venus, cross-domain) and why venus is the one that matters for a Windows
  guest - it is what a D3D-on-Vulkan layer sits on.
* **Windows 9x.**  Designed, not written (`docs/virtio-gpu.md` §5): 9x's GDI
  draws into a system-memory DIB and asks the driver only for
  `BeginAccess`/`EndAccess`, which is the *same* shape as the DOS banked window
  plus shadow, so the 9x driver is the same command layer in 32-bit over the
  transport `vinput9x.vxd` already proves on the machine.  The plan is three
  testable steps, the first of which (bring the device up on 98, put colour
  bars on a scanout, check the host's screenshot) needs no GDI at all.
* **The 16-bit formats.**  The core's format table has them; the mode table is
  32bpp-only because that is what this host's 2D path implements.  A host that
  takes `B5G6R5` gets a correct 16bpp mode (the masks are built from the
  negotiated format), but no such host has been tested against.
* **EDID.**  Read and answered through `4F15` when the device offers it (248
  bytes here); nothing yet *uses* it to pick a mode, and the driver's mode list
  is a fixed, honest set.
* **The cursor queue.**  `UPDATE_CURSOR`/`MOVE_CURSOR` are in the command
  layer and unused; on DOS the mouse is `VMOUSE.EXE` drawing its own cursor,
  and inventing a hardware cursor would need a reason first.
* **The blob path.**  Written, unreachable on this host (`RESOURCE_BLOB` is not
  even in the feature word: QEMU wants `udmabuf` or `rutabaga`), and the reason
  the whole driver is built around the transfer path rather than around blobs.

### The files

| Path | What it is |
|---|---|
| `docs/virtio-gpu.md` | the design: the device, the DOS driver, the 3D path and the 9x DIB-engine plan |
| `dos/inc/vgpu.h` | the protocol (commands, responses, formats, capsets, blobs) and the driver-side state |
| `dos/common/vgpu.c` | the command layer: request builders, the round trip, the 2D path, the 3D plumbing |
| `dos/gpu/vgpu_tsr.c` | `VGPU.EXE`: the VBE provider, the memory hunt, the mode table, the timer |
| `dos/gpu/vgpu_int.asm` | the `INT 10h` and `INT 08h` entry stubs, the register block, the private stack |
| `dos/tools/vgputest.c` | `VGPUTEST.EXE`: an ordinary VBE program (`TICK` = draw only, present nothing) |
| `dos/tools/e820test.c` | `E820TEST.EXE`: which memory-map call this firmware implements |
| `dos/tools/vbeint.asm` | the `INT 10h` call, and the window writers, for the tool |
| `tests/gpu_pixels.py` | the host half of the proof: the guest's `GPUBAR` claims against a screendump |

## 2026-12-24: virtio-input for DOS, and a host directory as a synthesised FAT16 volume

Two devices that had no DOS driver at all, and the two pieces of core they both
needed.  Per-driver write-ups: `docs/dos-mouse.md` and `docs/dos-9p.md`; the
status table in `README.md` is updated.

### The two pieces of core

* **`dos/common/flat16.asm` - reaching memory above 1 MB from 16-bit real
  mode.**  virtio-input and virtio-fs are *modern-only*: QEMU reports
  `disable-legacy=on` for both, so their configuration windows live in a memory
  BAR (0xFE000000 in the rig) that a real-mode 16-bit offset cannot address.
  The file is the classic unreal-mode window (protected mode without a far
  jump, a flat ES, back to real mode with the 4 GB limit cached), and the one
  thing that is *measured* rather than assumed is what a segment base is worth
  afterwards: `flat_init()` reads a dword of its own code through the window and
  picks between the descriptor's base (0) and the real-mode selector value
  (0x10 << 4).  On QEMU `-M pc` it is **0**, and `FLATEST.EXE` proves it against
  the BIOS data area (`FLATRESULT ok=1 phys=1 rw=1`, in the suite as `flat`).
  A V86 task (EMM386, a DPMI host) cannot make the switch at all, and the code
  detects that from `EFLAGS.VM` and refuses instead of crashing.
* **`dos/common/virtio1.c` - the virtio 1.0 transport.**  Capability walk,
  `VIRTIO_F_VERSION_1` + `FEATURES_OK`, three ring addresses per queue, a queue
  size the driver writes back, the notify multiplier and the ISR byte.  It is
  compiled in per build (`-DWITH_MODERN`, `build_modern_shared` in
  `tools/build_dos.sh`) because **VBLK.SYS is within 1.4 KB of the 64K ceiling**
  and the legacy drivers have no use for it.

### virtio-input (DOS) - done

`VMOUSE.EXE` is a resident **INT 33h** mouse driver fed by the device's event
queue, and `VINPUT.EXE` is the front end's own tool.  Verified in the suite:

    tests/run_all.sh input   -> VINPUTRESULT dev=1 name=1 rel=1 abs=0 events=8
    tests/run_all.sh mouse   -> MOUSERESULT driver=1 range=1 moved=1
                                        moved_x=1 moved_y=1 press=1 release=1
                                        mickeys=1

The events come from the host (QMP), sent only once the guest says it is
listening, because the device drops an event that arrives with no buffer
posted - which is what "no events arrived" in the 9x test actually was.

**Two facts about the device, read out of QEMU's source because guessing them
was wrong:** the device pops **one queue element per event** (a mouse report is
two events, so a single posted buffer loses the whole report - the
`virtio_input_queue_full` trace), and `EV_BITS` is answered **per event type
through `subsel`**, with the answer's length saying whether that class exists.
The absolute-axis range is selector **0x12**, not 2 (2 is the serial string).

**Four bugs, all from the same root: a resident `.EXE` is not a `.SYS`.**  A DOS
driver is one segment (CS = DS = ES); VMOUSE.EXE has two, and INT 33h is entered
with a stranger's DS.  (1) DS must be switched to the C data segment - with
DS = CS the handler wrote mouse state at the wrong offsets.  (2) The register
block must be in DGROUP *with* a `group` declaration: without it nasm resolves
`[_m_r_ax]` inside its own segment while the C compiler resolves the same symbol
as a DGROUP offset, and every INT 33h call answered 0 while the driver's log
said it had just stored 0xFFFF.  (3) The handler's private stack must be in the
data segment: `mov sp, _m_stack_top` is an immediate, so SS = CS put the stack
in the middle of the *code* segment, and the poll path's MMIO accesses (whose
GDT lives in that segment) overwrote the code being executed - an "Invalid
Opcode" a second after the first mouse event arrived.  (4) The entry stub saved
the caller's SS:SP *before* checking its re-entry depth, so a nested INT 33h
destroyed the outer call's saved stack pointer.

### virtio-9p + FAT synthesis - the sectors are verified, the drive letter is next

Three layers, in the suite as `tests/run_all.sh vfat`:

    VFATRESULT mount=1 build=1 bpb=1 fat=1 dir=1 data=1 lfn=1

* **9P2000.L** (`dos/common/v9p.c`) gained `Tgetattr`, multi-component walks and
  the 64-bit readdir cookie.  All three were needed and each was wrong first:
  the stat payload starts 7 bytes into the reply (every file read as zero bytes
  long until that was right); QEMU's virtfs refuses **a walk in place and a walk
  from an open fid** (`EINVAL`), so a path is one `Twalk` from an unopened root
  fid and fids come from a pool; and the readdir offset is an **opaque 64-bit
  cookie** (passing only its low half makes the last entry of every directory
  repeat forever).
* **`dos/common/vfs.c`** is the "host directory" interface with one back end per
  protocol: 9P today, FUSE/virtio-fs as the second entry.  For virtio-fs the
  harness role, the `virtiofsd` startup, the modern transport and the interface
  are all in place - the FUSE client itself is not written, and
  `docs/dos-9p.md` §2 says exactly what it owes.
* **`dos/common/vfat.c`** synthesises a **FAT16** volume: boot record, two FATs,
  a 512-entry root directory with VFAT long names, and a data area.  The volume
  claims **4085 clusters (about 8 MB)** even when the share holds one file,
  because DOS determines the FAT type from the cluster count and anything under
  4085 is read as FAT12.  Clusters are assigned in index order, so a share that
  does not change gets the same layout on every boot.  Read-only: writes are
  refused with "write protected" rather than pretended.

**And the drive letter is there**: `V9PFAT.SYS` (`dos/9p/v9pfat_drv.c`) is the
block device driver - one unit, one BPB out of the synthesised boot sector,
reads served through `vfat_read()`, writes refused - and DOS's own FAT driver
mounts the result.  `tests/run_all.sh 9pfat`:

    V9PFAT: one volume, 16405 sectors, 2 entries, label VIRTIO9X
    V9PFAT: first drive letter C
    C: cluster 4 bytes/sector 512 total 4085 free 4083 clusters
    (the host share's two files, with the sizes the 9P client read from it)

so the host directory is `C:` in DOS, with DIR, `AH=36h` free space (4085
clusters from *our* FAT, 4083 free) and the host's own file sizes.  The driver
asks for a **modern-only** 9p function (`virtio-9p-pci-non-transitional`, the
harness role `9p1=DIR`): a transitional queue cannot be shrunk, so its 29 KB
ring does not fit next to the synthesis, while the modern one is 6 KB and
`V9PFAT.SYS` comes out at 60,613 bytes with 4.9 KB of headroom.  There is no
INT 13h hook - a synthesised volume has no BIOS drive.

**What is deliberately still open** (each with the reason, not just a to-do):
the FUSE back end for virtio-fs; a legacy-transport build of the driver (the
ring then has to come from DOS memory at INIT); the read-write step with the
`.metadata` records of `docs/ROADMAP.md`; cursor drawing and INT 1Ch polling in
the mouse driver; the same two-line fix on the 9x input side; and the 8.3 name
rendering in VDIR's `DIR` listing (the entries themselves are right - VFATTEST
decodes them from the raw sector - but the kernel's DTA name is printed past
its eleven bytes).

### Test suite and rig

`tests/run_all.sh` now has **thirteen** tests (`probe blk scsi rng i13 vnet pkt
v9p flat vfat 9pfat input mouse`) - sixteen since 2026-12-25, which added
`e820`, `gpu` and `gpu_sync`: the new ones *of this round* are
`vfat` (the synthesis, read back sector by sector), `9pfat` (the volume DOS
mounts, as drive C:), `input` (the device with the host injecting events) and
`mouse` (the INT 33h driver with a program using the API).  The harness gained `--role input=mouse|tablet|keyboard`, `--role
virtiofs=DIR` (which starts `virtiofsd` itself) and `--inject-input`, which
sends the events **after the guest's own marker line appears** rather than on a
wall clock - an event that arrives before a buffer is posted is dropped by the
device, and a timed injection made that a coin flip.


## Verified working

* **VPROBE** against QEMU (FreeDOS floppy boot, headless, COM1 output):
  PCI discovery, the legacy 0.9.5 handshake, split virtqueues
  (`num=1024`, one page-aligned arena), `virtio-blk` read of sector 0,
  `virtio-scsi` INQUIRY + READ CAPACITY + READ(10), `virtio-rng` bytes.
  `RESULT blk=1 scsi=1 rng=1`.
* **VNET.SYS** (virtio-net as a Crynwr packet driver on INT 0x60): found by a
  real client through the signature scan, driver_info/access_type/
  get_address/send_pkt work, and an ARP request sent through it is answered
  and delivered back through both receiver upcalls
  (`PKTRESULT info=1 mac=1 send=1 rx=1`).  See docs/net-dos.md.
* **VSCSI.SYS** (virtio-scsi as a DOS block device), same test, same result:
  finds the virtio-scsi function, scans targets 0-7, READ CAPACITY, reads the
  partition table and the volume's BPB, and DOS then reports
  `C: cluster 4 bytes/sector 512 total 3570 free 3569 clusters` (one file on
  the SCSI disk).  Both drivers are built from `dos/blk/vblk_drv.c`: VBLK.SYS
  scans virtio-blk, VSCSI.SYS (`-DVSCSI_ONLY`) scans virtio-scsi.
* **VRNG.SYS** (virtio-rng as the DOS character device `VRNG$`), read through
  DOS: `RNGTEST` opens the device, reads 32 bytes and prints them -
  `RNGDATA 845C5C0E...`, `RNGRESULT ok=1`.  Two things the DOS device model
  forces: a character device is read **one byte at a time** and DOS asks for
  a *non destructive read* (`cmd 5`) before each read, so the driver keeps one
  byte of lookahead; and one virtio round trip per byte stalls after a dozen
  bytes, so the driver fetches a 32-byte pool per device request.
* **VBLK.SYS** (the DOS block device driver), end to end under FreeDOS 1.3:
  loads from CONFIG.SYS, brings the device up (reset, feature negotiation,
  queue PFN), parses the MBR (extended partitions included) or a
  superfloppy, takes the BPB from the volume's boot sector, registers a DOS
  block device, and DOS assigns the letter.  Then, *through DOS*:

      C: cluster 4 bytes/sector 512 total 3570 free 3568 clusters
            HELLO.TXT 36
            TWO.TXT 25

  i.e. `DIR C:\`, `AH=36h` (free space - which walks the FAT through the
  driver) and directory reads all work, with two files whose sizes are right
  and a free-cluster count that matches the FAT.  Driver stack high-water:
  554 of 4096 bytes.

## Bugs found and fixed in this round

* virtio-scsi chain order: the response is the *first* device-writable
  buffer, so a read is `request, response, data-in` (not request, data,
  response - QEMU's legacy path takes `in_sg[0]` as the response).
* SCSI CDBs are big-endian: the READ(10)/WRITE(10) LBA was written
  little-endian, which works for LBA 0 and fails every other sector with
  CHECK CONDITION / sense 05/21 ("LBA out of range").

* `dos_int21()` (the register-frame INT 21h helper) read and wrote the frame
  at the wrong offsets (ES from +16, flags written past the struct) and then
  used `[bp-2]` for the frame pointer although the pushed pointer lives at
  `[bp-10]`.  Both corrupted the caller's stack; VDIR's and VMAP's results
  were garbage because of it.  It now keeps everything on the stack and
  addresses the untouched argument at `[bp+4]`.
* The same helper's scratch words sat in the code segment but were addressed
  DS-relative; there is no asm-side data any more (works in a DGROUP .EXE and
  in the single-segment .SYS alike).
* `VDIR` asked `AH=36h` for drive N with a 0-based number; that call is
  1-based (0 = current), so asking about C: actually asked about B: - which
  on a one-floppy machine is the second letter of the same drive and put the
  guest into FreeDOS's "Remove diskette in drive A:, Insert diskette in drive
  B:" prompt (that was the "hang").
* `VDIR`'s FAT name printing and the entry sizes.

## The INT 13h hook (2026-12-23)

`device=vblk.sys /I13` works now, and `tests/run_all.sh i13` proves it: the
harness hot-plugs the virtio disk (so the firmware never saw it) and
`I13READ.EXE` reads a sector through INT 13h - a read that only the driver's
hook can answer - while `VDIR` still shows DOS's drive letter from the same
driver.  Three bugs, all in the hook plumbing rather than in virtio:

* **the hook ran on the same stack it was called from.**  The stub did
  `mov ss, cs / mov sp, _drv_stack_top`, and when the caller was *our own code*
  (the BIOS fingerprinting at init calls INT 13h) that is the very stack the
  INT frame and the caller's locals live on: the C hook's frames overwrote
  them, and the machine jumped to CS=0x03F8 (the COM1 port) and hung.  The
  hook now has its own 1K stack (`_i13_stack`) plus a re-entry guard, and a
  nested INT 13h is handed straight to the previous handler.
* **`i13_ext` clobbered ES and DI** ("ES:DI clear-ish" for AH=41h/48h - which
  neither call needs): it zeroed DI and set ES := DS without restoring either,
  so the C caller's live values were destroyed and the tool died right after
  the read, silently.  Both are saved now.
* the test tool itself used `seg_cs()` as its *data* segment, so the driver
  wrote the sector over the program's own code (the Watcom trap at offset 0).

`I13TST.SYS` (the minimal hook-only test driver, `tools/build_dos.sh i13test`)
was rewritten to the same structure, so the mechanism can still be debugged
without virtio.  The reproduction lives in the test rigs; the diagnosis came
from the QEMU monitor (`info registers` + `x/16i`): the CPU sitting at a
segment made of COM1 port numbers said "the frame was overwritten" at a glance.

## The pieces

| Path | What it is |
|---|---|
| `dos/common/asm16.asm` | port I/O (incl. 32-bit, which Watcom 16-bit lacks), linear-address memory access, DOS/BIOS calls - all `__cdecl` |
| `dos/common/pci16.c` | PCI config mechanism #1, BAR size/assignment |
| `dos/common/vq.c` | legacy split virtqueue, ring layout, polling, static page-aligned arena |
| `dos/common/vdev.c` | device discovery (type from the PCI **subsystem** ID) |
| `dos/common/vblk.c`, `vscsi.c`, `vrng.c` | the three device front ends |
| `dos/common/drvhdr.asm` | DOS device header, strategy/interrupt stubs, INT 13h stub |
| `dos/blk/vblk_drv.c` | VBLK.SYS: volumes, BPB handling, INT 13h |
| `dos/rng/` | VRNG.SYS: the `VRNG$` character device |
| `dos/net/` | VNET.SYS: the Crynwr packet driver (INT 0x60), documented in `docs/net-dos.md` |
| `dos/tools/` | VPROBE (all three devices), VDIR, VMAP, RNGTEST, VNETTEST, PKTTEST, SEROUT, I13TST |
| `tests/dos_harness.py` | boot floppy builder + headless QEMU runner (COM1, QMP screenshots, hot-plug, `--disk-copy` to put files on the test disk) |
| `tests/mon.py` | one-shot QEMU monitor command (registers/disassembly when something hangs) |
| `tools/build_dos.sh` | OpenWatcom + nasm build: `probe`, `tools`, `drv`, `i13test`, `all` |
| `docs/86box-virtio-bugs.md` | bugs found in the 86Box virtio family, with status |

## Test recipes

    # bring-up of all three device types
    tools/build_dos.sh probe
    tests/dos_harness.py --role blk --role scsi --role rng \
        --file build/vprobe.exe --run VPROBE.EXE --timeout 120

    # the block driver, with files on the virtio disk, verified through DOS
    tools/build_dos.sh tools drv
    tests/dos_harness.py --hotplug-blk \
        --disk-copy /tmp/HELLO.TXT:HELLO.TXT \
        --file build/vblk.sys:vblk.sys --file build/vdir.exe:vdir.exe \
        --file build/serout.exe:serout.exe --device "vblk.sys DEBUG" \
        --autoexec @tests/e2e_blk.txt --qmp /tmp/qmp.sock

## Open issues (in priority order)

1. ~~**INT 13h hook** (opt-in via `/I13`): hangs the guest.~~ **FIXED** - see
   "The INT 13h hook" below.  Was: hangs the guest.  It also hangs a
   minimal driver that only hooks INT 13h with no virtio anywhere, so the bug
   is in the hook itself (stub entry / frame handling / chain).  Both chaining
   styles were tried (far jump; vector swap + real `int 0x13`), and the entry
   frame was dumped - the caller is the FreeDOS kernel, but the register frame
   looks like a `jmp`-through-vector entry rather than a clean `int`.  Next
   step: gdb on QEMU (`-s -S`) and single-step the stub entry.
2. **QEMU/SeaBIOS and virtio disks**: SeaBIOS drives every virtio-blk it finds
   and DOS uses those as BIOS disks.  A virtio driver must reset the device and
   program its own queue, which kills SeaBIOS's queue, so DOS's BIOS drive for
   that disk hangs on the next access.  Design answer (written, but it depends
   on issue 1): fingerprint each BIOS drive (geometry + sector 0), match it
   against the disks we bring up, and serve that BIOS drive number ourselves.
   For testing, the harness hot-plugs the disk after firmware enumeration, so
   the BIOS never sees it.
3. **Image size**: VBLK.SYS is ~64K, the ceiling for a DOS driver, because the
   legacy interface cannot shrink a queue (writes to the queue size register
   are ignored by QEMU and 86Box) so a 1024-descriptor ring needs ~28K.  Fixes
   to consider: map only the parts of the ring the device actually touches,
   share the arena between queues, or use the modern transport.

* **virtio-net (DOS)**: front end + `VNET.SYS`, a Crynwr packet driver on
  INT 0x60 (`DEVICE=A:\VNET.SYS`).  Verified end to end under FreeDOS with
  virtio-net on slirp: `PKTRESULT info=1 mac=1 send=1 rx=1` - driver_info,
  access_type/get_address, send_pkt, receive by polling the used ring from
  INT 0x1C, and the client upcall (AX=0 for a buffer, AX=1 with the frame).
  The 9x NDIS miniport is `win9x/net/vnet9x.c` - see the section below and
  `docs/net-9x.md` for the interface facts it depends on.

## virtio-serial (DOS) - built, not yet verified (2026-12-23)

`win9x`-style byte pipe, but on the DOS side: `dos/common/vserial.c` is the
front end (queues 0/1, raw bytes - no header, nothing to negotiate, one
receive buffer always posted so an answer can arrive, transmit through a
bounce buffer), `dos/serial/vserial_drv.c` + `vserial_hdr.asm` are the
`VIRTCON$` character device, and `dos/tools/vsertest.c` is the round-trip
tool: it writes a line, waits for the host's answer and prints
`VSERESULT tx=1 rx=1`.  Both build (`tools/build_dos.sh drv` -> 52,481 bytes,
13K of headroom - the two rings are ~56K and come from DOS with `dos_alloc`,
the same trick VNET.SYS uses).

The rig side exists now (`--role serial` puts virtio-console on a host socket,
`--serial-peer` answers every line), and the driver *initialises and talks*:
with `device=vserial.sys DEBUG` the log shows

    VIRTCON: virtio-console at 0:4.0 io=C040
    VIRTCON: arena 0F6A 68K (image 3290 para)
    VSERIAL: queues: rx num=1024 tx num=1024
    VSERIAL: virtio-console ready, 1 port(s), queues 0/1
    VIRTCON: resident, device VIRTCON$
    VIRTCON: hello sent

so the handshake, both queues and the write path all run.  Two things are open
and they are what "verified" waits for:

* the guest -> host direction **works**: with the chardev replaced by a plain
  file (`tests/dos_harness.py --role serial --serial-file /tmp/out.txt`) the
  file receives exactly `VIRTCON: driver ready` - the driver's write reaches
  QEMU.  What did not work was the *socket* peer, which is a rig problem (it
  connects to a `server,nowait` socket that QEMU only drains once a client is
  there, and the guest writes during CONFIG.SYS processing, before the guest
  even reaches AUTOEXEC), not a driver problem;
* the host -> guest direction is therefore still unproven - the peer's reply
  has to arrive while the driver is polling for it;
* the boot does not get from the driver's INIT to AUTOEXEC.BAT (no
  `E2E-SERIAL-START`), which may be the same cause - or the arena bookkeeping
  (`RH_ENDADDR` = image + arena) telling DOS to release memory it should not.

Two bugs were found on the way and are fixed: `vdev_scan()` skipped
`VTYPE_CONSOLE` outright ("not a device we drive"), and the arena came from
INT 21h AH=48h - which, from a driver's INIT, hands back memory *inside the
driver's own block* (it returned the driver's own segment, and the two rings
were written over the driver: the machine hung).  VNET.SYS's pattern - claim
the memory by moving `RH_ENDADDR` past the image - is the correct one, and is
what this driver does now.  `tests/run_all.sh serial` runs the unfinished test;
it is deliberately not in the suite's default list, so CI stays green.

## Windows 95/98/Me

* **A Windows 98 SE machine installs and boots**: the unattended setup reaches
  the desktop (icons, taskbar, Start menu) and shuts down cleanly - verified on
  2026-12-23 00:05, with the desktop and the Start menu in `build/d4.png`.  This
  is what the two rig bugs below were blocking; the machine is now kept as the
  lfs base image `images/win98se-base.img.xz` so nobody has to install it twice.
  - The disk was formatted with the wrong geometry (255 heads where QEMU's
    BIOS reports 16), so 98's boot sector could not load IO.SYS: the disk was
    never bootable and setup could only loop on the setup floppy (which is why
    the earlier rounds saw 37 hours of "installing" with no install).  Two BPB
    words and the partition entry's end CHS fixed the existing image, and the
    rig now formats 16x63 (`tests/win9x_deploy.py --geometry` checks it).
  - The GUI phase stops at "You must provide computer and workgroup names"
    (and, at the first login, at the Add New Hardware wizard for the monitor)
    unless `MSBATCH.INF` carries a `[Network]` section - it does now.
* `win9x/scsi/vscsi9x.c` (SCSIPORT miniport) **compiles and links** against the
  real 98 DDK into `build/vscsi9x.mpd` - a PE32, subsystem native, exporting
  `DriverEntry` and importing the SCSIPORT services by name.  The previous
  round had this recorded as a link blocker; the premise was wrong, see
  `docs/win9x-plan.md` for how a 9x storage driver actually looks (RDC's IDENT
  9x build is the same shape) and for the three smaller things that were in
  the way (`-ecd` for the DDK's `__stdcall` convention, the `_*` name template
  for `DriverEntry`, and `win9x/common/io32.asm` for the port I/O).
* `win9x/scsi/vscsi9x.inf` installs it the way Microsoft's own 9x INFs and
  RDC's `IDENT9X.INF` do: `DefaultDestDir = 12` (WINDIR\SYSTEM\IOSUBSYS) and
  `DevLoader = *IOS` + `PortDriver = VSCSI9X.MPD` on the device node.
* `tests/win9x_check.sh` builds it and checks the image that came out, in CI
  without the closed DDK (stub link) - it catches the "linked as an LE VxD"
  and "decorated entry point" mistakes.
* `tests/win9x_deploy.py` is the headless install rig: mtools puts the .MPD in
  IOSUBSYS while the VM is stopped, a `.REG` and a Startup `.BAT` (REGEDIT /S)
  register it, and the driver's COM1 log is the result.
* The real **Windows 98 DDK** is unpacked in `~/ddk/win98ddk` (from the
  `win98ddk.exe` self-extractor: `inc/{miniport,scsi,scsiport,srb,ndis,
  ntddscsi}.h`, `lib/scsiport.lib`).  It is not redistributable, so it lives
  outside this tree; the build takes `DDKROOT`.
* **Tier 0.4, the newest data point (2026-12-23 13:20)**: the registration is
  now complete and *survives* a boot - after boot 2 the hive still has the
  `VSCSI9X` class node (MatchingDeviceId, DevLoader=*IOS, PortDriver=
  VSCSI9X.MPD), the hand-written Enum entry with `Driver=SCSI\0000`, and the
  Startup .BAT ran again (its COM1 lines are in the log: "V9X: registry
  imported", "V9X: VSCSI9X.MPD in WINDOWS/SYSTEM/IOSUBSYS").  IOS still loads
  nothing.  So the file, the class node and the Enum link are all in place and
  the remaining unknown is on IOS's side of the contract: what else it wants
  before it loads a port driver (the "install once through Device Manager and
  diff the hive" route was the plan for exactly this - it would show what
  SetupX writes that a hand-written registration does not, e.g. an extra value
  on the Enum entry or the class key).  Another thing to try is a *simpler*
  probe: take the working ESDI_506 port driver's node (hdc\0000) and see what
  a minimal "PortDriver=..." node has that ours lacks.
* **Tier 0.4, the previous state**: the deploy node is now complete - after the
  .REG escaping fix the guest's hive carries
  `MatchingDeviceId = PCI\VEN_1AF4&DEV_1004&SUBSYS_00081AF4&REV_00` plus the
  CompatibleIDs subkey, `DevLoader=*IOS`, `PortDriver=VSCSI9X.MPD` - and a
  second boot still does **not** bind the device: no `Enum` entry references
  `SCSI\0000`, and more tellingly the machine's whole `HKLM\Enum` tree has
  **no PCI branch at all** (branches: ESDI, FLOP, HTREE, INFRARED, MONITOR,
  Network, Root, SCSI - and `Enum\Root` only holds `*PNP0xxx`).  So this 98 SE
  install has not enumerated a single PCI function; the next things to check
  are (a) whether 9x's PCI enumerator is active on this install at all
  (Device Manager's "PCI bus" node / `PCI.VXD`), (b) the *exact* primary
  hardware id the enumerator would produce (the `REV_00` byte in particular -
  a different revision means the long form never matches, and matching may
  only be done against the primary id), and (c) whether the class key needs
  `Link`/`Icon` values the way `Class\hdc` has them.
* The earlier note (before the above): **The deploy is one step from working**: the .MPD is in
  `WINDOWS\SYSTEM\IOSUBSYS`, the registry node is in the hive with the port
  driver values *and* the matching identity values (`HardwareID` etc.), the
  machine boots with a hot-plugged virtio-scsi controller - and COM1 stays
  empty, i.e. IOS still does not load the miniport.  What a hand-written class
  node lacks is the device instance link that SetupX creates when the driver is
  installed from the INF; the next step is one install through Device Manager
  with `win9x/scsi/vscsi9x.inf` plus a diff of `SYSTEM.DAT` before and after,
  which says exactly which keys to add (see `docs/win9x-plan.md`).
* **All three of the things this bullet used to list as "not done yet" are
  built** (this line was two rounds stale): `vblk9x.mpd` and `vscsi9x.mpd` link
  as PE32 miniports, `vrng9x.vxd` is an LE VxD with no imports, and the 9x
  NDIS miniport for virtio-net not only builds but *loads* on the machine
  (`tests/win9x_net.sh`).  What is not done on 9x is the *binding*: see the
  PCI-enumeration note above and the round-3 section at the top of this file.
* Test rig: `tests/win9x_install.py` (host-partitioned 700 MB image + an
  unattended `MSBATCH.INF`, driven over QMP).  Win98 SE install works; the
  Windows ME ISO on archive.org advertises a product key that its own setup
  rejects, so ME is parked until a valid key is at hand.


## Windows 9x: virtio-net as an NDIS 4.0 miniport (2026-12-23)

`win9x/net/vnet9x.c` is the 9x side of virtio-net, and it is built the way the
in-box drivers on the Windows 98 SE CD are: a **PE32 image** (subsystem native,
entry point in place, imports resolved by name from `NDIS.SYS`) that NDIS.VXD
loads through the device node's `DevLoader=*ndis` + `DeviceVxDs=` pair.

Three things had to be established first, and each one is written up in
`docs/net-9x.md` with the evidence it came from (the CD's own drivers, read
with `tools/dumppe.py` and `tools/peimport.py`):

* the wrapper is initialised with `NdisInitializeWrapper` (that is the name the
  9x DDK's own `ndis.h` declares and the shipping drivers import; the NT-style
  `NdisMInitializeWrapper` also exists inside `NDIS.VXD`);
* a received frame goes up through `EthFilterDprIndicateReceive`, whose first
  argument is the Ethernet filter NDIS created for the adapter - the field at
  `[miniport_handle + 0xD8]` (both Intel's and CNet's drivers generate that
  exact `push [eax+0xD8]` at their indication call sites).  On 9x
  `NdisMIndicateReceivePacket` is a *macro*, not one of the names `NDIS.VXD`
  resolves, so it cannot be used;
* the DDK ships **no NDIS import library a Watcom link can read** (its
  `libndis.lib` is OMF, and neither `llvm-dlltool` nor `lld-link /lib` produces
  something wlink accepts), so `tools/mkimplib.py` generates one in the layout
  MSVC's `lib.exe` uses - the layout of the DDK's own `scsiport.lib`, which
  `tests/win9x_check.sh` now proves by regenerating that library and comparing
  the imports of the two linked images.

The driver polls (one NDIS timer re-armed from its callback, eight receive
buffers kept posted, the used ring drained in a loop), so it registers no
interrupt at all - the same rule the DOS drivers follow.  It answers the OIDs
an Ethernet stack asks for and serves `MiniportTransferData` from the frame it
last indicated.

Rig: `tests/win9x_net.sh` (two boots - the Startup `.BAT` imports the node, the
second boot is the load) with `tests/win9x_deploy.py --install-net` and
`--virtio-net`.  The guest's networking stack is installed (its registry has
`ndis.vxd`, `vip.386`, `vnetbios.vxd`, `NetClient`, `NetTrans`), which is what
makes the test possible at all.

## Windows 9x: the VxD foundation, the two bugs in the file format, and the one
## question that is still open (2026-12-23)

Two separate things, and they must not be conflated:

1. **The VxD code conventions are right.**  `DDB_Control_Proc` is a **VxD
   procedure**, not a C function (ebx = VM, eax = message, esi = reference
   data, edi = parameter, the answer in eax, `clc / ret`) and
   `win9x/common/vxdctl.asm` is the trampoline every VxD here links;
   `win9x/inc/vxd9x.h` documents it, and the VMM time-out ABI in
   `win9x/common/vmmsvc.asm` came from the DDK's own wrapper source.

2. **Two real bugs in the file this toolchain produced are fixed, and the
   loader's own complaint is now known.**  `docs/win9x-vxd-load.md` is the full
   measurement; the short version:

   * **the assembly was in a 16-bit object.**  `nasm -f obj` puts text in a
     default `__NASMDEFSEG` segment whose attribute stays 16-bit (`[bits 32]`
     does not change the segment on disk), so wlink emitted an LE object with
     flags `0x1043` - a type 9x's loader does not know, and *one* such object
     makes the whole driver invalid.  Every `.asm` now declares
     `section _TEXT class=CODE use32` and is merged into the C code's object
     (`0x2045`, the type that holds the DDB in 48 of the 49 usable in-box
     VxDs).
   * **wlink's `LOCKDATA` object has no `shared` bit** (`0x2043` where every
     in-box data object is `0x2023`), and the DDB it writes carries the 3.10
     SDK version, zero `DDB_Prev`/`DDB_Size`/`DDB_Reserved` and the 3.10
     target Windows version.  `tools/vxdpost.py` is now the last step of every
     VxD build (like `tools/mpdpost.py` for the miniport): it writes the object
     types, the DDB fields and the version MS's own linker writes, and
     `--verify` checks them for CI.
   * **`--boot-log on` never worked.**  It appended `BootLog=1` after
     `MSDOS.SYS`'s padding, outside `[Options]`, so `BOOTLOG.TXT` was never
     rewritten - the "BOOTLOG does not mention our VxD" conclusion of the
     previous rounds was read off a leftover file.  The rig inserts the switch
     inside `[Options]` now and every boot writes a fresh log.
   * **The loader does complain**, on the text screen at boot: with
     `device=<file>` in `SYSTEM.INI`'s `[386Enh]`, 9x's real-mode loader says
     *"A device file which may be needed to run Windows is built with an old
     beta version of Windows DDK"* (the string is in `VMM32.VXD`) for every
     file this tree builds.  In-box VxDs (`FILESEC.VXD`, `VFD.VXD`) load
     through the same arm without a word, and keep loading when patched with
     any of the candidate differences (SDK version, target version, entry
     point, entry-table flags, object flags, page alignment, VxD ID, the LE
     extension fields) - so those are eliminated, one boot each.

   **The one open question: wlink's VxD output itself is refused.**
   `win9x/test/minivxd2.c` (`tools/build_win9x.sh minivxd`) is the smallest
   VxD this toolchain builds - a DDB, the control trampoline and one COM1
   line, 4.6 KB, no driver code - and 9x rejects it with the same message after
   `vxdpost --fix` gave it the same shape as an in-box file.  So the subject is
   the LE wlink emits, not this pack's drivers; `docs/win9x-vxd-load.md` lists
   the next three moves (read the predicate out of `VMM32.VXD` at file offset
   0xDD58, or make the post-link pass emit MS's exact stub/header layout, or
   use another producer for the image).  Until one of them lands, the VxDs are
   "MS-shaped but unproven" and nothing here claims one has run.

## Windows 9x: the VxD loader is solved, and so is the layer under it (2026-12-23, evening)

The one open question of the day - *why does 9x refuse every VxD this tree
builds* - has an answer, and with it the first VxD of the pack runs on the real
machine (docs/win9x-vxd-load.md has the disassembly and the evidence):

* **`DDB_Prev` must be the dword 0x50726576.**  `'Prev'` as MSVC packs a
  multi-character constant (first character in the high byte), so the bytes in
  an in-box VxD are 76 65 72 50.  `tools/vxdpost.py` wrote the ASCII bytes
  'P','r','e','v' in file order - the value 0x76657250 - and 9x's loader
  (VMM32.VXD, the check at file offset 0x366C that the message path at 0x364C
  follows) compares `cmp dword [bx], 0x50726576` and refuses the file with
  "built with an old beta version of Windows DDK".  With the value written
  correctly, `build/minivxd2.vxd` loads through `[386Enh] device=` and prints
  its line on COM1, and the boot continues to the desktop.  (The screenshots of
  the previous round had been showing a leftover `device=STUBMS.VXD` line, so
  nothing after it was being tested; `--system-ini-reset` now drops those.)
* **The VMM service calls under it.**  `win9x/common/vmmsvc.asm` had three
  mistakes, each now documented with the DDK file it was checked against: the
  `int 20h` service word is one dword `(device<<16)|service`; `_PageAllocate`,
  `_PageFree` and `_MapPhysToLinear` are CDecl services the DDK wraps with
  `VxDJmp` (arguments on the stack, jump bit 0x8000 in the service word);
  `_PageAllocate`'s pType is `PG_SYS` (1) and its flags (`PageContig` 4,
  `PageFixed` 8, `PageLocked` 0x80, `PageZeroInit` 1) are the eighth argument.
  A VxD also has to `_MapPhysToLinear` device MMIO: ring 0 does not see all of
  physical memory linearly.

**virtio-input on the machine.**  `vinput9x.vxd` now loads and brings the
device up end to end: `1af4:1052` (virtio-input is modern-only - no legacy I/O
BAR, so `win9x/common/virtio32.c` gained the virtio 1.0 transport: the
capability walk for the four windows, the MMIO accessors, VIRTIO_F_VERSION_1 +
FEATURES_OK, per-queue desc/driver/device addresses, the notify multiplier and
the ISR ack), both queues set up (num 1024), the configuration window answers
("QEMU Virtio Mouse"), the event buffer is posted and the poll time-out is
armed - `VINPUT9X: result ok=1`.  `tests/win9x_input.sh mouse` drives it with
QMP-injected EV_REL / button events (a virtio-*mouse* is the relative device;
the absolute one is virtio-tablet).

**The storage miniport: class name corrected, IOS still silent.**  The deploy
rig had been writing the port-driver node under `Services\Class\SCSI\0000`;
`SCSI.INF` on the 98 SE CD declares the class `SCSIAdapter`
(`[Version] Class=SCSIAdapter`, GUID {4d36e97b-...}), and IOS's class is that
one - `SCSI` is the enumerator branch the CD-ROM instances live in.  The rig
now writes `SCSIAdapter` (class node and the Enum instance's `Driver` value).
`tests/win9x_miniport.sh` still ends with an empty COM1 after boot 2: the
registration is in the hive, the file is in IOSUBSYS, and IOS does not call
the port driver's entry point.  The remaining suspects are the same as before
this round - this 98 SE install has enumerated no PCI function at all (its
`HKLM\Enum` has ROOT\*PNPxxxx, ESDI/FLOP/SCSI device instances and no PCI
branch), so CONFIGMG has no device instance to start and its `DevLoader=*IOS`
is never reached.  The next honest step is an install through 98's own path
(INF + Add New Hardware, or MSBATCH.INF at setup time) on a machine whose PCI
bus is enumerated - or finding out why this install's PCI enumerator is idle
(the BIOS PCI interface is there: a DOS probe calling INT 1A/B101 gets
AL=1, EDX="PCI ", version 2.10).

**virtio-net's NDIS 4.0 miniport loads (2026-12-23 18:34).**  `tests/win9x_net.sh`
now PASSes: the guest imports the Net class node + Enum entry (StartUp .BAT),
and on the second boot `NDIS.VXD` loads `WINDOWS\SYSTEM\VNET9X.SYS` and the
driver runs:

    VNET9X: DriverEntry
    VNET9X: NdisMRegisterMiniport -> 00000000
    VNET9X: virtio-net NDIS 4.0 miniport for Windows 9x

So the NDIS side of a 9x NIC works with the same kind of registry node the
storage driver's install writes - and the class node name it uses (`Net`) is
the one 98's own INFs use.  What is not yet observed is the adapter
initialisation after registration (the virtio-net function found, the MAC, the
poll timer) - the test stops at the driver's entry line, and a boot with
`--virtio-net` after the install is the next look.
