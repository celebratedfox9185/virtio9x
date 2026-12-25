# virtio9x roadmap - where the pack is, and what is worth building next

Status date: 2026-12-22.  This is the planning document for the driver pack:
what exists, what the constraints are, and in which order the remaining virtio
devices are worth doing for **DOS** (FreeDOS / MS-DOS, 16-bit real mode) and
**Windows 95/98/Me** (32-bit VxD / `.MPD`).

Per-driver status in one page: `README.md`.  How to build, boot and debug
everything (tools, media, the installed 98 SE image, the QMP tricks, the traps):
`docs/RUNBOOK.md`.  What is verified right now, with the bugs behind it:
`STATUS.md`, `docs/win9x-plan.md`.

---

## 1. Where the pack stands

| Piece | DOS | Windows 9x |
|---|---|---|
| virtio transport (legacy 0.9.5 PCI, split virtqueue) | **done**, verified | 32-bit twin compiles (`win9x/common/virtio32.c`) |
| virtio-blk | **done** (`VBLK.SYS`, DOS drive letter, partitions, BPB) | miniport model chosen, not linked yet |
| virtio-scsi | **done** (`VSCSI.SYS`, targets 0-7) | `vscsi9x.c` **links** into `vscsi9x.mpd` (a PE, as a 9x storage driver is - see `win9x-plan.md`); install on the VM not confirmed yet |
| virtio-rng | **done** (`VRNG.SYS`, `VRNG$` character device) | `vrng9x.vxd` needs no imports - buildable today |
| virtio-net | **done** (`VNET.SYS`, Crynwr packet driver, ARP round trip verified) | `vnet9x.sys`, an **NDIS 4.0 miniport** - builds with no DDK (generated import library), INF and headless deploy rig done; whether 9x's NDIS loads it is the open question (`tests/win9x_net.sh`) |
| tools | VPROBE, VDIR, VMAP, VNETINFO, SEROUT, I13TST | - |
| test rigs | headless QEMU + FreeDOS floppy builder, 86Box as conformance target | Win98 SE unattended install in QEMU, headless driver install rig (`tests/win9x_deploy.py`) |

Two findings shape everything below:

* **A single 64K segment per DOS driver.**  DOS loads a `.SYS` into one
  segment, and the legacy transport cannot shrink a queue, so a 1024-entry
  ring costs ~28K.  Anything new for DOS must either fit next to it or live in
  a second driver.
* **A 9x storage driver is a PE image** (subsystem native, exports
  `DriverEntry`, imports the ScsiPort services by name), not an LE VxD - so
  wlink builds it with `format windows nt` and the DDK's COFF import library
  works; the earlier "9x storage needs Microsoft's linker" was a symptom of
  linking the wrong format.  A **VxD** (rng, serial, input) still has to avoid
  imports, because *that* format has none - everything it needs is a VMM
  service (the numbers are in `win9x/common/vmmsvc.asm`, taken from the DDK's
  service table), and its `DDB_Control_Proc` must be a VxD *procedure*, not a C
  function (`win9x/common/vxdctl.asm`; see `docs/win9x-plan.md`).  A **network**
  miniport is a PE image like the storage one but resolves its imports from
  `NDIS.SYS`, whose import library the DDK does not ship and
  `tools/mkimplib.py` therefore generates.

---

## 2. Design rules that keep the pack small

1. **Block device underneath beats filesystem driver.**  Whatever produces
   bytes - a real disk, a host directory, a memory image - is presented as
   sectors.  DOS's own FAT driver and 9x's `DISKTSD`/`IOS` then give drive
   letters, `DIR`, `FORMAT` and long file names for free, and one piece of code
   serves both operating systems.
2. **Polled I/O.**  No interrupts, no ISRs, no `EMM386` interaction, and it
   works on machines whose PIRQ router was never programmed (86Box, some
   real BIOSes).  Every request completes before the entry point returns.
3. **One core, two modes.**  The virtio core is written twice - 16-bit real
   mode and 32-bit flat - but with the same structure and the same bug list
   (see `docs/86box-virtio-bugs.md`; the big-endian CDB and the
   response-first chain order were found on the DOS side and applied to both).
4. **Test headless.**  FreeDOS boots from a generated floppy, results go to
   COM1, screenshots and keystrokes come over QMP.  Nothing needs a display,
   which is what makes 20 test runs per change affordable.

---

## 3. The candidate devices, ranked

Legend: **S** = days, **M** = one to two weeks, **L** = a month,
**XL** = a research project.  "DOS/9x" columns are the effort for that guest.

### Tier 0 - finish what is open (do this first)

| Item | Why | Effort |
|---|---|---|
| ~~`VRNG.SYS` (DOS character device `VRNG$` + `RNGTEST`)~~ **done** | the last of the three devices the pack promised; read through DOS in the suite (`RNGRESULT ok=1`) | - |
| 9x `vscsi9x.mpd` install + first I/O (**the link is done** - it is a PE, `format windows nt`) | unlocks **all** of 9x storage, and with it CD-ROM (`CDTSD`), 32-bit disk access and real-mode-free operation | M -> S |
| 9x `vblk9x.mpd` (virtio-blk translated to SCSI CDBs, the way RDC's IDENT does ATA) | so `-device virtio-blk` also works on 9x, not only virtio-scsi | M (mostly reuse) |
| `vrng9x.vxd` | needs no imports; also the template for every later 9x VxD | S |
| INT 13h hook fix (`/I13`) | makes FDISK/SYS/boot-sector tools work against our disks from real mode | M |

### Tier 1 - highest value per effort

| Device | What it buys | DOS | 9x | Notes |
|---|---|---|---|---|
| **virtio-net** (finish 9x) | networking on 9x with no emulated NIC | done | **M** | NDIS 4 miniport (`.VXD`); the DDK's `ndis.h` + `SRC_NET` samples are unpacked.  DOS side is done and is also the natural base for a TCP/IP stack test. |
| **virtio-serial / virtio-console** | a host↔guest pipe with no network at all: logs, `cat > /dev/vport0p0` file drop, a second console | **S** | **S-M** | One or two queues, port list in config space.  On DOS a character device (`VIRTCON$`, read/write) plus a `VCOPY`-style tool; on 9x a VxD exposing the same INT 2Fh API and, later, a COM port via `COMM_DRV`. |
| **virtio-input** | a working, *absolute* mouse (and keyboard) instead of PS/2 | **S-M** | **M** | DOS: an `INT 33h` mouse driver fed from the event queue - genuinely nicer than `CUTE Mouse` on a tablet device.  9x: a VxD mouse driver; the alternative is to keep PS/2 for 9x and only fix DOS. |
| **virtio-gpu, 2D** | real high resolutions and a linear framebuffer on QEMU | **done** | **L** | Done on DOS 2026-12-25: `VGPU.EXE`, a VESA/VBE provider on INT 10h over a banked window and a shadow above 1 MB, checked from both sides (`tests/run_all.sh gpu` and `gpu_sync` compare the host's screenshot with the bars the guest says it drew).  Measured, and it changed what this row used to say: `RESOURCE_BLOB` is **not offered** on either machine this pack has been tested on (QEMU wants `udmabuf` or `rutabaga`), so the *transfer* path is the one that works and the one written - the blob commands are in the core and unused (`docs/virtio-gpu.md` §1, §4).  On 9x it is a DIB-engine display driver (VBEMP is the reference), designed in `docs/virtio-gpu.md` §5 and still L. |

### Tier 2 - the "host folder as a drive" family

**virtio-fs / 9P with a FAT32/16 synthesis layer** (the idea in the brief:
guest-side FAT emulation, metadata in `.metadata` on the host directory).

This is the most interesting item in the list, and the block-device rule makes
it tractable:

* **Transport**: implement a small VFS core with two back ends - `9P2000.L`
  first (QEMU has `-virtfs` built in, so the test rig needs nothing extra) and
  `virtio-fs` (FUSE) second for virtiofsd.  ~1 queue, tag-based request/
  response, no DAX at first.
* **Presentation**: a *block device* whose sectors are synthesised FAT16 or
  FAT32 - BPB, FAT tables, root and sub-directory entries with **VFAT long
  names** generated from the host names.  DOS 6.22 gets FAT16, FreeDOS 7.10
  and 9x get FAT32 with LFNs.
* **Metadata**: a `.metadata` file in the shared directory (append-only
  records keyed by host name) holding the 8.3 alias, DOS attributes,
  create/modify/access times in DOS format and the cluster run assigned to
  each file.  Stable cluster assignment matters: DOS caches cluster numbers,
  so a file must keep its clusters across mounts.  `.metadata.lock` for a
  single-writer rule; rewrite atomically through a temp file + rename.
* **Writes**: dirty-cluster bitmap -> file extents -> FUSE/9P `WRITE`; the
  directory writes are parsed back into create/delete/rename/metadata ops.
  Read-only mode first (no `.metadata` needed at all), then read-write.

Effort: **L** read-only for DOS, **XL** read-write.  Since 2026-12-25 the 9x
side is *not* a second implementation at all: `dos/common/{v9p.c,vfs.c,vfat.c}`
are compiled a second time against the 9x transport
(`win9x/inc/v9p32compat.h`, `tools/build_win9x.sh 9p`) and `V9P9X.VXD` mounts the
share and reads the volume back on 98 - so what is left on 9x is not the code
but the *drive letter*, which is a property of the storage stack it has to go
through (`docs/dos-9p.md` §8: IOS and a port driver bound to a device instance,
and this machine's 98 install enumerates no PCI function at all).

| Device | What it buys | DOS | 9x |
|---|---|---|---|
| **virtio-9p** + FAT synthesis | mount a host directory as a drive letter | **done (RO)** - `V9PFAT.SYS` + `tests/run_all.sh 9pfat` | **the same three files, recompiled** (`V9P9X.VXD`); the share mounts and the volume reads back on 98 - what is missing is 9x's own storage stack binding it (drive letter, `docs/dos-9p.md` §8) |
| **virtio-fs** (same layer, other transport) | same, higher performance | +M | " |
| **virtio-balloon** | return unused DOS memory / 9x pages to the host | M (XMS/EMS reporting is mostly cosmetic) | M (VMM page lists) - low value, skip unless asked |

### Tier 3 - sockets, sound, and 3D (research)

| Device | Reality check |
|---|---|
| **viosock (virtio-vsock)** | The *guest* side is one of the easiest virtio devices (rx/tx/event queues, small packet header): a DOS TSR with an INT 2Fh socket API plus `VGET`/`VPUT` tools would give host file transfer with no TCP/IP stack at all.  **But** the host side needs `vhost-vsock-pci` and `/dev/vhost-vsock`; in this sandbox that device may not be usable, and 86Box has no vsock.  9x needs the same TSR (DOS box) or a Winsock provider (XL).  Effort: M for DOS, and it is worth doing *if* the host side is available - verify before committing. |
| **virtio-snd** | DOS: present a Sound Blaster 16 (DSP + DMA emulation) whose playback is the virtio-snd tx queue - technically elegant, but the SB emulation is the work, not virtio (L).  9x: an audio VxD/WDM driver (XL). |
| **virtio-gpu with virgl (or venus)** | **Since 2026-12-25 the *device* half is written**: the capset probe, the contexts, `SUBMIT_3D` (with the fence that keeps the pack's "complete before the call returns" rule) and the blob commands are in `dos/common/vgpu.c`, and no part of the 2D driver assumes 2D - `docs/virtio-gpu.md` §4 is the design, §4.1 the three front ends (virgl = Gallium, venus = Vulkan, cross-domain = a Windows guest).  What is missing is a *guest-side API*: for a Vulkan-in-the-guest path (the one a D3D-on-Vulkan layer like `d7vk` sits on) that is a Vulkan ICD speaking venus, and a `virtio-gpu-gl` device in the rig (one line of `-device`; this host has none, so `capsets=0` today).  Reality check: virgl is a Gallium *command stream*; the guest needs a Gallium driver that speaks it.  For 9x that means building a virgl-capable Mesa ICD for Win9x (Mesa has no 9x target any more) - and only then DiRT/Glide-over-OpenGL wrappers have something to sit on.  Glide/D3D -> Vulkan directly is not reachable from 9x: there is no Vulkan loader or ICD model in that OS.  Verdict: keep 2D; treat 3D as a separate research project with a prototype on **DOS** first (a Glide subset over virgl is the historically proven route, cf. glide passthrough).  XL+. |
| **virtio-can, virtio-mem, virtio-pmem, virtio-iommu, vDPA** | nothing for these guests.  Skip. |

### q35 / PCIe: making DOS and 9x work on a modern chipset

This is not one device but the reason a driver pack like this exists: on q35
(ICH9) a DOS or 9x machine loses almost every legacy path it used to rely on,
and the virtio drivers are what puts the functionality back.  What actually
changes:

| q35 reality | what breaks for DOS/9x | what the pack does about it |
|---|---|---|
| no PIIX IDE, SATA behind AHCI only | the in-box `ESDI_506.PDR` (9x) and BIOS-IDE assumptions (DOS) find nothing; q35 has no IDE disk at all | virtio-blk / virtio-scsi **are** the disk path - already done for DOS, which is why q35 is a test-matrix item for DOS today |
| PCIe root complex, functions behind root ports, bus numbers > 1 | a driver that only scans bus 0-1 sees nothing | `vdev_scan` now walks every bus and skips empty ones (one config read each) |
| no ISA DMA, no legacy ISA sound | SB/DMA-based DOS audio and 9x audio drivers have nothing to talk to | virtio-snd (Tier 3) is the only route; on q35 the HDA controller has no DOS driver |
| INTx routing via ICH9 PIRQ, often left unprogrammed by the firmware | interrupt-driven drivers never see their interrupt | all drivers **poll** the used ring; no ISR, no PIRQ dependency |
| PCIe BARs (64-bit memory, I/O BARs still allowed) | drivers that assume a fixed 1M memory window | the transport only needs BAR0's I/O window, and assigns it itself if firmware left it zero |
| boot: the BIOS must find C: | DOS and 9x both boot through INT 13h; on q35 there is no IDE to boot from | two routes: (a) **SeaBIOS' own virtio-blk/scsi driver** boots the disk and 9x's protected-mode miniport takes over, (b) our **option ROM** (the INT 13h hook, Tier 0) provides INT 13h for the virtio disks even when the firmware has none |
| ACPI-only, no PIIX4 | 9x in "APM/ACPI" modes can hang on shutdown/timing | machine-configuration guidance in the docs; not a driver fix |

So "q35 support" concretely means:

1. **Test matrix** - every driver on `-M pc` and `-M q35`, with the disk on
   virtio-blk, virtio-scsi and (for comparison) AHCI; DOS and 9x.
2. **Boot story** - virtio as the boot controller: SeaBIOS can already boot
   it, and the option ROM makes it independent of the firmware.  For 9x the
   miniport (Tier 0) is what makes the protected-mode switch work, which is
   the same work that makes q35 usable at all.
3. **AHCI fallback (optional, out of scope for now)** - a second `.MPD` for
   ICH9 AHCI would let 9x boot a plain SATA disk on q35.  The miniport
   skeleton, the DDK headers and the test rig are all reusable; it is a
   separate driver, not part of the virtio pack.

---

## 4. Sequence

| Phase | Content | Acceptance |
|---|---|---|
| 1 | `VRNG.SYS`, `vrng9x.vxd`, finish the 9x miniport link, `vblk9x.mpd` | DOS: `RNG.COM` returns entropy; 9x: virtio-scsi + virtio-blk disks visible in Device Manager, `fdisk`/`format`/`scandisk` pass |
| 2 | virtio-net on 9x (NDIS), INT 13h hook | 9x pings the gateway; DOS `FDISK` sees a virtio disk from real mode |
| 3 | virtio-serial (both), virtio-input for DOS | `COPY CON > VIRTCON$` shows up on the host; mouse works in a DOS game |
| 4 | ~~virtio-gpu 2D for DOS (VBE)~~ **done 2026-12-25**, q35 test matrix | 1024x768x32 in DOS on QEMU - mode `0x142` is published and `tests/run_all.sh gpu` sets a mode and checks the host's pixels; the q35 matrix is still open |
| 5 | 9P + FAT32 synthesis, read-only | host directory appears as drive `D:` in DOS and 9x, long names included |
| 6 | same, read-write with `.metadata` | file copy both ways, `scandisk` clean after a remount |
| 7 | virtio-gpu 2D for 9x (DIB engine - designed, `docs/virtio-gpu.md` §5), virtio-snd for DOS | 9x desktop at 1024x768; SB-compatible sound in a DOS game |
| R | 3D research: virgl on DOS (Glide subset), Mesa-ICD feasibility for 9x | prototype or a written "no" with evidence |

## 5. Infrastructure to build along the way

* **86Box conformance runs** for every driver (the virtio device family there
  is ours, so it stays a second implementation to test against - see
  `docs/86box-virtio-bugs.md`).
* **MS-DOS 6.22** in the matrix (the media is downloaded): our DOS drivers
  claim 3.x-7.x support; FreeDOS is the only OS actually booted so far.
* **Win95 OSR2** and **Win ME** installs (Win ME needs a working product key;
  the archive.org ISO's advertised key is rejected by its own setup).
* A **9x driver install rig**: drop the `.MPD`/`.INF` into the image, reboot
  headless, read the result over COM1 - the same trick the DOS rig uses.
