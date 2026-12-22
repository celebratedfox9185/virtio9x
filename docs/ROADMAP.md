# virtio9x roadmap - where the pack is, and what is worth building next

Status date: 2026-12-22.  This is the planning document for the driver pack:
what exists, what the constraints are, and in which order the remaining virtio
devices are worth doing for **DOS** (FreeDOS / MS-DOS, 16-bit real mode) and
**Windows 95/98/Me** (32-bit VxD / `.MPD`).

---

## 1. Where the pack stands

| Piece | DOS | Windows 9x |
|---|---|---|
| virtio transport (legacy 0.9.5 PCI, split virtqueue) | **done**, verified | 32-bit twin compiles (`win9x/common/virtio32.c`) |
| virtio-blk | **done** (`VBLK.SYS`, DOS drive letter, partitions, BPB) | miniport model chosen, not linked yet |
| virtio-scsi | **done** (`VSCSI.SYS`, targets 0-7) | `vscsi9x.c` **compiles** against the real 98 DDK, link blocked (see `win9x-plan.md`) |
| virtio-rng | front end verified; `.SYS` wrapper to write | `vrng9x.vxd` needs no imports - buildable today |
| virtio-net | **done** (`VNET.SYS`, Crynwr packet driver, ARP round trip verified) | NDIS miniport not started |
| tools | VPROBE, VDIR, VMAP, VNETINFO, SEROUT, I13TST | - |
| test rigs | headless QEMU + FreeDOS floppy builder, 86Box as conformance target | Win98 SE unattended install in QEMU (running) |

Two findings shape everything below:

* **A single 64K segment per DOS driver.**  DOS loads a `.SYS` into one
  segment, and the legacy transport cannot shrink a queue, so a 1024-entry
  ring costs ~28K.  Anything new for DOS must either fit next to it or live in
  a second driver.
* **9x storage needs Microsoft's linker** (or LE surgery) to emit the VxD
  import records for `SCSIPORT.PDR`; everything that talks to **VMM/IOS
  services** instead (rng, net, serial, input) links with wlink today.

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
| `VRNG.SYS` (DOS character device `VIRTIORNG$` + `RNG.COM`) | the last of the three devices the pack promised, front end already verified | S |
| 9x `vscsi9x.mpd` link + install + first I/O | unlocks **all** of 9x storage, and with it CD-ROM (`CDTSD`), 32-bit disk access and real-mode-free operation | M |
| 9x `vblk9x.mpd` (virtio-blk translated to SCSI CDBs, the way RDC's IDENT does ATA) | so `-device virtio-blk` also works on 9x, not only virtio-scsi | M (mostly reuse) |
| `vrng9x.vxd` | needs no imports; also the template for every later 9x VxD | S |
| INT 13h hook fix (`/I13`) | makes FDISK/SYS/boot-sector tools work against our disks from real mode | M |

### Tier 1 - highest value per effort

| Device | What it buys | DOS | 9x | Notes |
|---|---|---|---|---|
| **virtio-net** (finish 9x) | networking on 9x with no emulated NIC | done | **M** | NDIS 4 miniport (`.VXD`); the DDK's `ndis.h` + `SRC_NET` samples are unpacked.  DOS side is done and is also the natural base for a TCP/IP stack test. |
| **virtio-serial / virtio-console** | a host↔guest pipe with no network at all: logs, `cat > /dev/vport0p0` file drop, a second console | **S** | **S-M** | One or two queues, port list in config space.  On DOS a character device (`VIRTCON$`, read/write) plus a `VCOPY`-style tool; on 9x a VxD exposing the same INT 2Fh API and, later, a COM port via `COMM_DRV`. |
| **virtio-input** | a working, *absolute* mouse (and keyboard) instead of PS/2 | **S-M** | **M** | DOS: an `INT 33h` mouse driver fed from the event queue - genuinely nicer than `CUTE Mouse` on a tablet device.  9x: a VxD mouse driver; the alternative is to keep PS/2 for 9x and only fix DOS. |
| **virtio-gpu, 2D only** | real high resolutions and a linear framebuffer on QEMU | **M** | **L** | No virgl: use `RESOURCE_BLOB` (host-visible, works with `blob=on`) or the transfer path to get a linear framebuffer, then present it as a **VESA/VBE** mode list from our own INT 10h handler.  On 9x this is a DIB-engine display driver (VBEMP is the reference).  This is the honest ceiling without 3D. |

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

Effort: **L** read-only for DOS, **XL** read-write; 9x reuses the whole thing
once the miniport links, because it is *still just a disk*.

| Device | What it buys | DOS | 9x |
|---|---|---|---|
| **virtio-9p** + FAT synthesis | mount a host directory as a drive letter | L (RO), XL (RW) | free once the miniport links |
| **virtio-fs** (same layer, other transport) | same, higher performance | +M | " |
| **virtio-balloon** | return unused DOS memory / 9x pages to the host | M (XMS/EMS reporting is mostly cosmetic) | M (VMM page lists) - low value, skip unless asked |

### Tier 3 - sockets, sound, and 3D (research)

| Device | Reality check |
|---|---|
| **viosock (virtio-vsock)** | The *guest* side is one of the easiest virtio devices (rx/tx/event queues, small packet header): a DOS TSR with an INT 2Fh socket API plus `VGET`/`VPUT` tools would give host file transfer with no TCP/IP stack at all.  **But** the host side needs `vhost-vsock-pci` and `/dev/vhost-vsock`; in this sandbox that device may not be usable, and 86Box has no vsock.  9x needs the same TSR (DOS box) or a Winsock provider (XL).  Effort: M for DOS, and it is worth doing *if* the host side is available - verify before committing. |
| **virtio-snd** | DOS: present a Sound Blaster 16 (DSP + DMA emulation) whose playback is the virtio-snd tx queue - technically elegant, but the SB emulation is the work, not virtio (L).  9x: an audio VxD/WDM driver (XL). |
| **virtio-gpu with virgl** | The 3D story the brief asks about.  Reality: virgl is a Gallium *command stream*; the guest needs a Gallium driver that speaks it.  For 9x that means building a virgl-capable Mesa ICD for Win9x (Mesa has no 9x target any more) - and only then DiRT/Glide-over-OpenGL wrappers have something to sit on.  Glide/D3D -> Vulkan directly is not reachable from 9x: there is no Vulkan loader or ICD model in that OS.  Verdict: keep 2D; treat 3D as a separate research project with a prototype on **DOS** first (a Glide subset over virgl is the historically proven route, cf. glide passthrough).  XL+. |
| **virtio-can, virtio-mem, virtio-pmem, virtio-iommu, vDPA** | nothing for these guests.  Skip. |

### "q35"

q35 is a chipset (ICH9), not a device.  Our drivers are chipset-agnostic -
they enumerate PCI, assign BAR0 if firmware left it zero, and poll - so
supporting q35 is a **test-matrix** item, not code:

* i440fx and q35, IDE / AHCI / virtio-blk / virtio-scsi combinations;
* q35 has no IDE: for DOS the virtio drivers become the *only* disk path,
  which makes the earlier "SeaBIOS claims the virtio disk" problem more
  visible (it is why the harness hot-plugs disks);
* for 9x, booting from virtio-scsi needs the miniport (Tier 0) - and that is
  the same work that makes AHCI-less q35 usable.

---

## 4. Sequence

| Phase | Content | Acceptance |
|---|---|---|
| 1 | `VRNG.SYS`, `vrng9x.vxd`, finish the 9x miniport link, `vblk9x.mpd` | DOS: `RNG.COM` returns entropy; 9x: virtio-scsi + virtio-blk disks visible in Device Manager, `fdisk`/`format`/`scandisk` pass |
| 2 | virtio-net on 9x (NDIS), INT 13h hook | 9x pings the gateway; DOS `FDISK` sees a virtio disk from real mode |
| 3 | virtio-serial (both), virtio-input for DOS | `COPY CON > VIRTCON$` shows up on the host; mouse works in a DOS game |
| 4 | virtio-gpu 2D for DOS (VBE), q35 test matrix | 1024x768x32 in DOS on QEMU; full matrix green on i440fx and q35 |
| 5 | 9P + FAT32 synthesis, read-only | host directory appears as drive `D:` in DOS and 9x, long names included |
| 6 | same, read-write with `.metadata` | file copy both ways, `scandisk` clean after a remount |
| 7 | virtio-gpu 2D for 9x (DIB engine), virtio-snd for DOS | 9x desktop at 1024x768; SB-compatible sound in a DOS game |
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
