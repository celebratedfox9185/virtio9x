# virtio9x roadmap - where the pack is, and what is worth building next

Status date: 2026-12-25 round 6 (previous revision 2026-12-25 round 5; the
deltas since then are marked *new* / *done* below, so the reasoning of the older
revision stays readable).  Round 6 closed the three things round 5 named as
missing above `VSCSI.SYS` - the ASPI manager, the CD-ROM/`MSCDEX` layer and
devices whose logical blocks are not 512 - and added the static checks that go
with them (`tools/check_images.py`, `tools/check_tests.py`, three new pitfall
rules, cppcheck and `gcc -fanalyzer` over the whole tree, `make check`).  This is the planning document for the driver pack: what exists,
what the constraints are, and in which order the remaining virtio devices are
worth doing for **DOS** (FreeDOS / MS-DOS, 16-bit real mode) and **Windows
95/98/Me** (32-bit VxD / `.MPD`).

Per-driver status in one page: `README.md`.  How to build, boot and debug
everything (tools, media, the installed 98 SE image, the QMP tricks, the traps):
`docs/RUNBOOK.md`.  What is verified right now, with the bugs behind it:
`STATUS.md`, `docs/win9x-plan.md`.

---

## 1. Where the pack stands

| Piece | DOS | Windows 9x |
|---|---|---|
| virtio transport | **done**, verified: legacy 0.9.5 PCI (`dos/common/vq.c`) *and* virtio 1.0 (`dos/common/virtio1.c`) with the unreal-mode window above 1 MB (`dos/common/flat16.asm`) | **done**, verified on the machine: the same two transports in `win9x/common/virtio32.c` (capability walk, MMIO, VERSION_1/FEATURES_OK, per-queue addresses), MMIO mapped with `_MapPhysToLinear` |
| virtio-blk | **done** (`VBLK.SYS`: drive letter, MBR + extended partitions, BPB; INT 13h hook opt-in) | **builds** — `vblk9x.mpd` links as a SCSIPORT miniport that translates CDBs; not loaded, because the *whole* IOS path is blocked (next row) |
| virtio-scsi | **done** (`VSCSI.SYS`, targets 0-7, disks of 512/2048/4096 byte blocks) **and the two drivers above it** (2026-12-25, round 6): `VCDROM.SYS` (a CD-ROM for `MSCDEX`) and `VASPI.SYS` (an ASPI manager, i.e. pass-through) — `dos/scsi/README.md`, `STATUS.md` round 6 | **builds, installed, not loaded** — the .MPD and its `.INF` are in place and the registry node survives a boot; IOS never calls the entry point, and the reason is now known: this 98 SE install **enumerates no PCI function at all** (`STATUS.md`, `docs/win9x-plan.md`) |
| virtio-rng | **done** (`VRNG.SYS`, `VRNG$` character device) | **builds** — `vrng9x.vxd`, no imports (VMM services only); the loader question that blocked every VxD was answered 2026-12-23 (`DDB_Prev`), so it is expected to run, but it has not been re-run since |
| virtio-net | **done** (`VNET.SYS`, Crynwr packet driver on INT 60h, ARP round trip verified) | **loads on the machine** — `vnet9x.sys`, an NDIS 4.0 miniport (PE32, generated import library); `tests/win9x_net.sh` PASSes at the `DriverEntry`/`NdisMRegisterMiniport` line.  Adapter bring-up (PCI function, MAC, poll timer) and any packet traffic are the next observation |
| virtio-serial / console | **one direction** — `VIRTCON.SYS` comes up, both queues, and its write reaches the host (`--serial-file` receives `VIRTCON: driver ready`); host -> guest and the boot's trip to AUTOEXEC are still open | **builds** — `vscon9x.vxd` (greeting + PING/PONG from a VMM time-out); not re-run since the loader was fixed |
| virtio-input | **done** — `VMOUSE.EXE` (resident INT 33h driver) + `VINPUT.EXE`, over the 1.0 transport; `input`, `mouse` and `flat` all in the suite | **runs, events still missing** — `vinput9x.vxd` brings the modern transport up and reaches `result ok=1`, and the 2026-12-25 re-run shows the `_PageAllocate` bug is gone; **but the driver's `SYS_DEVICE_INIT` runs twice** (two arenas in one boot), which is the new lead for "no events arrived" (*new*) |
| virtio-gpu | **done for 2D** — `VGPU.EXE`, a VBE provider on INT 10h, banked window + shadow, checked from both sides (`gpu`, `gpu_sync`) | **device half runs on the machine** — `VGPU9X.VXD` puts eight colour bars on scanout 0 and `tests/win9x_gpu.sh vga` compares the host's screendump with the guest's claims (*new*).  What is left is the DIB-engine DDI, i.e. turning it into a desktop |
| virtio-9p + FAT synthesis | **done (read-only)** — the host directory is a DOS drive letter (`V9PFAT.SYS`) | **the same three files recompiled** — `V9P9X.VXD` mounts the share and reads the synthesised volume back on 98 (*new*); what is missing is 9x's storage stack binding it to a letter, i.e. the same IOS/Enum wall as the miniports |
| tools | VPROBE, VDIR, VMAP, RNGTEST, VNETTEST, PKTTEST, SEROUT, I13TST, I13READ, V9PTEST, VFATTEST, VINPUT, MOUSTEST, FLATEST, E820TEST, VGPUTEST | (none of its own: the 9x tests read COM1 and a screendump) |
| test rigs | headless QEMU + FreeDOS floppy builder, 16 tests in `tests/run_all.sh`, **now also on `-M q35` via `MACHINE=`** (*new*), 86Box as a conformance target | Win98 SE unattended install (one run on the rig machine, snapshotted to `images/` - not in the tree), headless deploy rig (`tests/win9x_deploy.py`), and the six 9x driver tests (`tests/win9x_*.sh`) behind `tests/win9x_run.sh` |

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

The 2026-12-22 tier 0 is **empty**: `VRNG.SYS`, the INT 13h hook, the 9x
`vscsi9x.mpd` *link* and `vblk9x.mpd` are all done, and the VxD loader question
that shadowed all of them was answered on 2026-12-23 (`DDB_Prev`, see
`docs/win9x-vxd-load.md`).  What is left at this priority is not a driver at
all, but two things in the layer *under* the 9x drivers plus two loose ends the
last round exposed:

| Item | Why | Effort |
|---|---|---|
| **make 98 enumerate its PCI bus** (`HKLM\Enum` on this install has no PCI branch at all) | it blocks *four* things at once: the storage miniports, the 9x drive letter for 9P, the net adapter's bring-up, and any `DevLoader=*IOS`/`*ndis` binding.  Routes, cheapest first: install once through the INF + Add New Hardware and diff the hive; find why this install's enumerator is idle (the BIOS interface is there: INT 1A/B101 answers AL=1, `EDX="PCI "`, v2.10); or bind through a root-enumerated node instead of a PCI one | M |
| **9x virtio-input: the events** | the device is up (`ok=1`) and the events still do not arrive.  **New lead (2026-12-25)**: `SYS_DEVICE_INIT` runs *twice* in one boot with two different arenas, so the first instance's posted buffer is not the one the device is talking to - the deploy registers the VxD both in `Services\VxD` and in `[386Enh]`.  One boot with only one of the two registrations decides it | S |
| **DOS virtio-console: the receive direction** | tx is proven (the host's `--serial-file` receives the driver's greeting), rx and the boot's trip to AUTOEXEC are not.  `tests/run_all.sh serial` runs the unfinished test; it is deliberately out of the default list | S-M |
| **the 9x GPU re-present from the VMM time-out** | it starts failing after the first present (`control queue failed (2)` on `SET_SCANOUT`) while the picture stays up.  The test rides on the first present; the real driver will present from `EndAccess`, so this has to be steady before the DDI sits on it (`docs/virtio-gpu.md` §5.4) | S |
| **re-run the three 9x VxDs the loader bug hid** (`vrng9x.vxd`, `vscon9x.vxd`, and `vinput9x.vxd`'s event path) | the loader was fixed on 2026-12-23 and the GPU/9P VxDs have run since; the other three have not been re-run, so their rows still say "builds" | S each |
| **virtio-rng's intermittent failure on DOS** | it is the pack's only *verified* driver that is not reliable: about one boot in three returns a short read (`RNGDATA` 5 or 11 bytes, `RNGRESULT ok=0`) or never completes.  It is also now the suite's only flaky test, so it will be visible on every CI run (see `STATUS.md` round 3 for the two bugs already fixed on the way and the DEBUG run that separates the remaining two causes) | S |
| **a disk and a CD-ROM on one virtio-scsi controller** (2026-12-25) | `VSCSI.SYS` and `VCDROM.SYS` each program the request queue of the controller they find, and bringing a device up *resets* it, which invalidates every queue on that device - so today one controller serves one of them.  A disk and a CD-ROM on one controller is the common real layout, and the shape of the fix is known and cheap: one driver image with **two device headers** (a block device and the MSCDEX character device), which is what the MSCDEX specification itself describes for a driver that supports several drives.  A virtio-scsi device also has several request queues, but a reset clears all of them, so two *images* cannot share one controller - one image, two headers, is the answer | M |
| **the 9x half of the 4Kn work** (2026-12-25) | `win9x/scsi/vscsi9x.c` now reads the device's block length once and refuses a request whose CDB would move more than the SRB's buffer holds (memory corruption is a worse answer than an error), but the *positive* half - the 512-to-4096 translation through a bounce block, which `dos/blk/vblk_drv.c` does - is not written.  It needs the miniport to load first (`HKLM\Enum`, the item above), because a translation nobody can run is a guess | M |

### Tier 1 - highest value per effort

| Device | What it buys | DOS | 9x | Notes |
|---|---|---|---|---|
| **virtio-net** (finish 9x) | networking on 9x with no emulated NIC | **done** | **S** | the NDIS 4.0 miniport loads; what is left is the adapter bring-up after registration (the PCI function, the MAC from the config window, the poll timer) and a ping.  Everything needed is already in `win9x/net/vnet9x.c` and `docs/net-9x.md`; the machine has a full network stack installed |
| **virtio-serial / virtio-console** | a host↔guest pipe with no network at all: logs, `cat > /dev/vport0p0` file drop, a second console | **S** (only rx left) | **S** (re-run) | One or two queues, port list in config space.  On DOS a character device (`VIRTCON$`, read/write) plus a `VCOPY`-style tool; on 9x a VxD exposing the same INT 2Fh API and, later, a COM port via `COMM_DRV`. |
| **virtio-input** | a working, *absolute* mouse (and keyboard) instead of PS/2 | **done** | **S-M** | DOS: done and verified (INT 33h driver, `mouse`/`input`/`flat` in the suite).  9x: the event queue is the last mile, then feeding 9x's own pointer (a VxD mouse driver, or `VMOUSE`'s 9x twin) |
| **virtio-gpu, 2D** | real high resolutions and a linear framebuffer on QEMU | **done** | **M-L** (device half done) | Done on DOS 2026-12-25: `VGPU.EXE`, a VESA/VBE provider on INT 10h over a banked window and a shadow above 1 MB, checked from both sides (`tests/run_all.sh gpu` and `gpu_sync` compare the host's screenshot with the bars the guest says it drew).  Measured, and it changed what this row used to say: `RESOURCE_BLOB` is **not offered** on either machine this pack has been tested on (QEMU wants `udmabuf` or `rutabaga`), so the *transfer* path is the one that works and the one written - the blob commands are in the core and unused (`docs/virtio-gpu.md` §1, §4).  On 9x the *device* half now runs on the machine (`VGPU9X.VXD`, `tests/win9x_gpu.sh vga`), so what is left is the DIB-engine DDI over the command layer that already works (VBEMP is the reference; `docs/virtio-gpu.md` §5.5). |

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

Every phase below that is marked **done** is done for *DOS* and verified in
the suite; the 9x half of a phase is only done when a `tests/win9x_*.sh` run
says so.

| Phase | Content | Acceptance |
|---|---|---|
| 1 | `VRNG.SYS`, `vrng9x.vxd`, finish the 9x miniport link, `vblk9x.mpd` | DOS: **done** (`RNGRESULT ok=1`); the 9x half builds and installs but nothing is bound, because the machine enumerates no PCI function - so the acceptance is *still the PCI/Enum work in tier 0*, not more driver code |
| 2 | virtio-net on 9x (NDIS), INT 13h hook | DOS INT 13h hook: **done** (`tests/run_all.sh i13` reads a sector from a hot-plugged disk).  9x: the miniport loads; *pings the gateway* is the remaining acceptance |
| 3 | virtio-serial (both), virtio-input for DOS | **done** except the console's receive direction: `COPY CON > VIRTCON$` shows up on the host (verified with `--serial-file`), the mouse works in a DOS program (`mouse` test).  The 9x console VxD is built and not re-run |
| 4 | ~~virtio-gpu 2D for DOS (VBE)~~ **done 2026-12-25**, q35 test matrix | 1024x768x32 in DOS on QEMU - mode `0x142` is published and `tests/run_all.sh gpu` sets a mode and checks the host's pixels; the q35 matrix is still open |
| 5 | 9P + FAT16 synthesis, read-only | **done for DOS** (`V9PFAT.SYS`, the share is `C:` with DOS's own `DIR`) and the volume is verified on 98 too (`V9P9X.VXD`); *appears as a drive in 9x* still needs the same PCI/Enum work, or a root-enumerated node, or an IFS driver (`docs/dos-9p.md` §8) |
| 6 | same, read-write with `.metadata` | file copy both ways, `scandisk` clean after a remount - **not started** (the synthesis is read-only and says so) |
| 7 | virtio-gpu 2D for 9x (DIB engine - the device half is done, `docs/virtio-gpu.md` §5.5), virtio-snd for DOS | 9x desktop at 1024x768; SB-compatible sound in a DOS game |
| R | 3D research: virgl on DOS (Glide subset), Mesa-ICD feasibility for 9x | prototype or a written "no" with evidence.  The one measurement to make first is a `virtio-gpu-gl` device in the rig (`--role gpu=gl`) on a host with a render node - this host has none (`egl: no drm render node available`, `capsets=0`) |

## 5. Infrastructure to build along the way

* ~~**the static checks**~~ **done 2026-12-25 (round 6)**: `tools/sast.sh`
  (which CI's `sast` job runs) now runs three project tools plus two generic
  analysers, and `make lint` / `make check` / `tools/install_hooks.sh` are the
  ways in.  The three project tools: `tools/check_pitfalls.py` (the rules that
  each came out of a real bug - the round-6 addition is ASM-SEGMENT, the
  `push cs` return frame that a missing `segment` directive breaks),
  `tools/check_images.py` (what a *loader* sees in what the build produced:
  the device header at offset 0, the image ending where `_resident_end` says,
  `.MPD` = PE and `.VXD` = LE) and `tools/check_tests.py` (the suite's own
  wiring: a name in the default list with no function behind it fails
  silently, an artefact no build function in the `all` case produces does not
  exist, an `e2e_*.txt` nobody uses is a deleted test's data).  The generic
  ones now cover the whole tree rather than a hand-written list of
  directories - cppcheck over every C file, and `gcc -fsyntax-only -fanalyzer`
  over the ones gcc can parse (53 of them; the 4 that need the closed DDK and
  the 6 that use a Watcom-only initializer are counted, not silently skipped).
* ~~**q35 / PCIe test matrix**~~ **started 2026-12-25**: `tests/run_all.sh`
  takes `MACHINE=q35` and CI runs the DOS suite on both machine types.  This is
  the evidence the whole q35 section above needs, and it is one environment
  variable rather than a new rig.
* **86Box conformance runs** for every driver (the virtio device family there
  is ours, so it stays a second implementation to test against - see
  `docs/86box-virtio-bugs.md`).  Nothing in the tree runs 86Box yet, and the
  one open device bug there (legacy PCI IDs) is worth a run of `VPROBE` against
  it.
* **MS-DOS 6.22** in the matrix (the media is downloaded): our DOS drivers
  claim 3.x-7.x support; FreeDOS is the only OS actually booted so far.
* **Win95 OSR2** and **Win ME** installs (Win ME needs a working product key;
  the archive.org ISO's advertised key is rejected by its own setup).
* **A 9x runtime CI job** on a runner that has the machine image: the six
  `tests/win9x_*.sh` tests are excluded from public CI only because each of
  them boots the 700 MB installed machine (made locally, not in the tree) twice
  under TCG.  `.forgejo/workflows/win9x-rig.yml`
  is that job, dispatch-only, waiting for a runner with the image.
* A **`-M q35` 9x machine**: the 98 machine boots `-M pc`; the same drivers on
  q35 would test the claim the pack exists for (no IDE, no ISA DMA, PIRQ
  routing unprogrammed) on the guest that has the least margin.
