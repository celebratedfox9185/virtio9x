# virtio9x — virtio guest drivers for DOS and Windows 9x

VirtIO device drivers for **FreeDOS / MS-DOS** (16-bit real mode) and
**Windows 95 / 98 / Me** (32-bit VxD / PE miniport): virtio-blk, virtio-scsi,
virtio-rng, virtio-net, virtio-serial, virtio-input, virtio-gpu and virtio-9p
(plus the FAT synthesis that turns a host directory into a drive).  On DOS all
eight are written and verified, and the SCSI side has **three faces**: the
block device (`VSCSI.SYS`), a CD-ROM driver for `MSCDEX` (`VCDROM.SYS`) and an
ASPI manager for pass-through (`VASPI.SYS`, all three in `dos/scsi/`); on 9x
four of them run on the machine (the console, the display, the host directory,
and input's bring-up), the NDIS miniport loads, and the storage stack is what
is left - the exact state per
driver is the table below, and `STATUS.md` is the evidence for each line.  The
interesting case is the one that has no other driver: on a modern chipset
(q35) DOS and 9x lose every legacy path they used to rely on — no PIIX IDE, no
ISA DMA, no VGA, interrupt routing often left unprogrammed — and these drivers
are what puts the functionality back.

Four rules shape everything here:

1. **Block device underneath beats filesystem driver.**  Whatever produces
   bytes (a real disk, a host directory) is presented as *sectors*: DOS's own
   FAT driver and 9x's `DISKTSD`/`IOS` then give drive letters, `DIR`, `FORMAT`
   and long file names for free, and one piece of code serves both systems.
2. **Polled I/O.**  No interrupts, no ISRs, no `EMM386` interaction: every
   request completes before the entry point returns.  It works on machines
   whose PCI interrupt router was never programmed.
3. **One core, two modes.**  The virtio core exists twice — 16-bit real mode
   (`dos/common/`) and 32-bit flat (`win9x/common/`) — with the same structure,
   the same request formats and the same bug list (`docs/86box-virtio-bugs.md`).
4. **Test headless.**  FreeDOS boots from a generated floppy, Windows 98 SE
   boots an installed image; results come back on COM1 and screenshots over
   QMP, so nothing needs a display (20 runs per change are affordable).

## Status

Legend: **done** = verified on a real boot with a real device · **builds** =
compiled and/or linked, not yet verified end to end · **not started**.

| Driver | DOS (FreeDOS, MS-DOS) | Windows 95/98/Me |
|---|---|---|
| virtio transport (legacy 0.9.5 PCI, split virtqueue) | **done** — `VPROBE`: `RESULT blk=1 scsi=1 rng=1` | **runs** — `win9x/common/virtio32.c` (legacy I/O window + the **modern virtio 1.0** transport: capability windows, MMIO, VERSION_1/FEATURES_OK, per-queue addresses, notify multiplier — needed because virtio-input is modern-only); a VxD maps the windows with `_MapPhysToLinear` |
| **virtio-blk** | **done** — `VBLK.SYS`: drive letter, MBR + extended partitions, BPB; through DOS `DIR C:\`, `AH=36h`, file sizes and free clusters all correct | **builds** — `win9x/blk/vblk9x.c` is a SCSIPORT miniport that translates the CDBs 9x sends into virtio-blk requests (INQUIRY/READ CAPACITY answered locally, READ/WRITE/SYNCHRONIZE CACHE to the device), linked into `vblk9x.mpd` with its `.INF`; loaded only as far as the scsi one until the install works |
| **virtio-scsi** | **done** — `VSCSI.SYS`: targets 0-7, partition table + BPB, same end-to-end test as blk, built from `dos/blk/vblk_drv.c` with `-DVSCSI_ONLY` (`dos/scsi/README.md` is the map of the three drivers that share this front end).  **The device's own logical block length is used** (512 / 2048 / 4096): the request path counts in the device's blocks and DOS is given a 512 byte sector view of them, with one cached block per device so a sector costs one request per *block* and a write is a read-modify-write (`tests/run_all.sh disk4k` mounts a 4Kn disk and reads a file off it).  A *volume* whose own BPB claims sectors larger than 512 is refused with a log line - a real 4Kn disk ships a 4096 byte sector FAT, and that is measured to hang the FreeDOS kernel at device init (`STATUS.md` round 6, `dos/scsi/README.md`) | **builds, installed, not loaded yet** — `win9x/scsi/vscsi9x.c` links into `vscsi9x.mpd` (a PE32, the format a 9x storage driver really is — see `docs/win9x-plan.md`), `vscsi9x.inf` and the headless deploy rig are done; IOS does not pick the port driver up from a hand-written registry node yet.  The 2026-12-25 review found two real bugs in this file that no test could have caught while it does not load: the request chain had the data **before** the response (wrong for a read — the device would have written the response into the data buffer, spec 5.6.6.1 and `dos/common/vscsi.c`'s own comment), and `ScsiPortGetPhysicalAddress()`'s Length — how far the run it just translated reaches — was thrown away, so a non-contiguous SRB buffer had the device write past it.  Both fixed: `win9x/common/srb32.c` walks the buffer into runs and the chain carries one descriptor per run.  The two deep reviews then found two more: the target was taken from `Srb->PathId` (the *bus*, always 0 here) instead of `TargetId`, so a second virtio-scsi disk was invisible and its I/O went to the first one, and the device extension was read (`ext->found`) before being zeroed - SCSIPORT is not documented to hand over zeroed memory.  `STATUS.md` round 5b has both |
| **virtio-scsi as a CD-ROM** (`VCDROM.SYS`) | **done** — the device driver `MSCDEX` wants: a character device (`/D:` name, unit count, OPEN/CLOSE/RM), READ LONG in 2048 byte cooked sectors with High Sierra *and* Red Book addressing, the IOCTL group (device header address, device status, sector size, volume size, media check) and the tray commands (START STOP UNIT, PREVENT/ALLOW MEDIUM REMOVAL).  `tests/run_all.sh cdrom` boots it against a QEMU `scsi-cd` with an ISO-9660 image the rig builds itself, and `CDTEST.EXE` plays MSCDEX's part through exactly the interfaces the specification defines: open the device, IOCTL 4402h for the header address, then the IOCTL group and READ LONG straight at the driver - it reads the Primary Volume Descriptor ("VIRTIO9X-CD", 24 blocks of 2048) and checks the driver's volume size against the file system's.  No raw (2352 byte) reads and no audio: refused, and the device status word says so | (9x needs none of this: the in-box CDROM class driver binds to the miniport by INQUIRY - see the virtio-scsi row) |
| **SCSI pass-through / ASPI** (`VASPI.SYS`) | **done** — an ASPI manager for DOS: the `SCSIMGR$` character device, the entry point handed out by `INT 21h AX=4402h` (the documented way a client connects), `SC_HA_INQUIRY`, `SC_GET_DEV_TYPE`, `SC_EXEC_SCSI_CMD` and `SC_RESCAN_SCSI_BUS`, with `SC_ABORT_SRB`/`SC_RESET_DEV` *refused* rather than reported as done.  `tests/run_all.sh aspi` has a client do all of it: two HA_INQUIRYs (one per word order of the far pointer, which the entry point accepts either way), GET_DEV_TYPE, and an INQUIRY through `SC_EXEC_SCSI_CMD` that prints the device's own `QEMU HARDDISK`.  Underneath, one `scsi_passthru()` - the same chain, poll and sense/unit-attention retry the block and CD drivers use, so pass-through cannot become a second implementation of the transport | 9x needs no manager of its own: its ASPI (`WNASPI32.DLL`/`APIX.VXD`) is *generic over miniports*, so the virtio-scsi miniport is the pass-through there |
| **virtio-rng** | **done** — `VRNG.SYS`, the `VRNG$` character device; `RNGTEST` reads 32 bytes through DOS (`RNGRESULT ok=1`), **10 boots out of 10**.  It was the pack's only flaky test (about one boot in three) and the flake was **not** in the driver: a character device read through INT 21h is *cooked* by default, where 0x1A means end-of-file and 0x03 is `^C` (FreeDOS `handle_break`), and this stream is random — so one boot in three ended in a truncated read or at the `(A)bort, (I)gnore, (R)etry, (F)ail?` prompt, with the driver having completed every request.  The test tool sets the handle to binary (raw) first (`IOCTL 4401h`, bit 5), which also makes one read one device request instead of 32.  Chasing it did expose two real defects, both fixed (`STATUS.md` round 3: the per-byte requests, and a 64K-wrap segment bug) | **builds** — `vrng9x.vxd` (an LE VxD, no imports: VMM services only), built by `tools/vxdpost.py` into the shape 9x's loader takes.  The loader question that had it silent is **solved** (2026-12-23: `DDB_Prev` must be the dword `0x50726576`; `docs/win9x-vxd-load.md` is the disassembly), so this file is expected to run — it has simply not been re-run since.  **And it could not have come up**: a 1024 entry legacy ring needs 33284 bytes from the start of the block and the driver asked for 8 pages (32768), so `v32_q_setup()` could never succeed; it is 16 pages now (`STATUS.md` round 5b) |
| **virtio-net** | **done** — `VNET.SYS`, a Crynwr packet driver on `INT 0x60`; an ARP request through it is answered and delivered (`PKTRESULT info=1 mac=1 send=1 rx=1`), then `VNTTEST` does the same through both queues | **loads on the machine** — `vnet9x.sys`, an NDIS 4.0 miniport (PE32, imports by name from `NDIS.SYS`, own generated import library): 98's `NDIS.VXD` loads it from the hand-written Net class node + Enum entry, `NdisMRegisterMiniport` returns 0 and the driver logs its entry point - `tests/win9x_net.sh` PASSes.  The adapter bring-up (virtio-net found, MAC, polling) and a ping are the next thing to confirm.  The receive path had a real bug until 2026-12-25: `indicate_frame()` copied the frame into the adapter's own buffer and then passed the *original* pointer — the device's receive buffer, released the moment the call returns — as the address, the header and the lookahead; every pointer is the copy now, and `docs/net-9x.md` has the 9x-specific interface facts and the evidence for each |
| INT 13h hook (`VBLK.SYS /I13`, option ROM) | **done** — fixed 2026-12-23 (a stack collision, an ES/DI clobber in the INT 13h helper, and a wrong segment in the test tool); `tests/run_all.sh i13` reads a sector through INT 13h from a hot-plugged disk and `I13READ.EXE` is the tool | same code |
| virtio-serial / virtio-console | **one direction verified** — `VIRTCON.SYS` (the `VIRTCON$` byte pipe) comes up against QEMU's virtio-serial and its write reaches the host (a `--serial-file` chardev receives `VIRTCON: driver ready`); host -> guest (the peer's reply, which is what `VSERTEST` waits for) is still unproven, and the boot does not reach AUTOEXEC after the driver's init | **builds and runs, one direction open** — `vscon9x.vxd`: a VMM-only VxD that brings the console up, greets the host, and polls the receive queue from a VMM time-out (`PING` -> `PONG`), i.e. both directions with no client program.  The re-run of 2026-12-25 (after the loader fix of 2026-12-23) shows it comes up - `virtio-console at 00:04.00 io C040`, the `_PageAllocate` block verified against the page table (`physical 00FA0000, page table entry 00FA0207`), queues ready, greeting sent, `result ok=1` - and then `=== PARTIAL: the VxD ran, the PING round trip did not answer ===`.  The two `SYS_DEVICE_INIT` runs in that boot are the same double init as virtio-input and the shared suspect (the deploy registers the VxD in two places), so the next run is one boot with one registration |
| virtio-input (mouse, `INT 33h` on DOS) | **done** — `VMOUSE.EXE` is a resident **INT 33h** driver fed by the device's event queue (position, buttons, mickeys, ranges), and `VINPUT.EXE` is the front-end tool; both go through the **virtio 1.0 transport** (`dos/common/virtio1.c`) and the **unreal-mode window above 1 MB** (`dos/common/flat16.asm`) that a modern-only device needs.  `tests/run_all.sh input` injects the events over QMP and the guest decodes them (`VINPUTRESULT dev=1 name=1 rel=1 abs=0 events=8`); `tests/run_all.sh mouse` drives the DOS mouse API (`MOUSERESULT driver=1 range=1 moved=1 press=1 release=1 mickeys=1`); `tests/run_all.sh flat` is the address-window measurement on the machine | **runs on the machine** — `vinput9x.vxd` loads, finds `1af4:1052`, brings the modern transport up, sets up both queues, reads the configuration window (`device name "QEMU Virtio Mouse"`), posts the event buffer and polls it from a VMM time-out: `VINPUT9X: result ok=1`; `tests/win9x_input.sh mouse` injects EV_REL/button events over QMP and reads **"the device came up, no events arrived"**: the 32-bit front end posts a *single* event buffer, and QEMU's virtio-input pops one queue element **per event**, so a two-event report is dropped (`docs/dos-mouse.md` §3 has the trace and the fix - which is what the DOS front end now does).  **And a 2026-12-25 measurement corrects that conclusion**: the event buffer the VxD hands the device was named by an address that was not a physical one at all (see `STATUS.md`, the `_PageAllocate` bug), so "no events arrived" was the device writing into memory that does not exist.  The address is measured and verified now (`v32_phys_probe()`), and **the re-run of 2026-12-25 01:59 is clean up to the events**: the bring-up reads `at 00:04.00`, the modern windows, `device name "QEMU Virtio Mouse"`, `event buffer posted`, `result ok=1` - and the events still do not arrive, with a new lead: `SYS_DEVICE_INIT` runs **twice in one boot** (two `_PageAllocate` blocks, two posted buffers, two poll time-outs) because the deploy registers the VxD both under `Services\\VxD` and in `[386Enh]`, so the second instance takes the device away from the first.  `tests/win9x_console.sh` shows the same double init, which makes it the rig's registration rather than this driver.  **The round-4 re-run settles that half**: with one registration (`--vxd-deploy` no longer writes the `[386Enh]` line as well) there is exactly **one** `SYS_DEVICE_INIT`, one arena, one posted buffer, one poll time-out — and the events *still* do not arrive (`used_idx 0000` on every poll), so the double init was not the cause of that either.  The rig was also hiding the question: the injection's QMP reply went to `/dev/null`, so "the event never left the host" read exactly like "the driver never saw it"; the reply is checked now (`INPUT EVENT REJECTED`) |
| virtio-gpu, 2D (and the 3D path, designed in) | **done for 2D** — `VGPU.EXE` is a resident **VBE provider on INT 10h**: `4F00`-`4F03`/`4F05`/`4F06`/`4F07` plus the driver's own `4FF0`-`4FF2`, five 32bpp modes (`0x140`-`0x144`) published out of the *negotiated* pixel format, and drawing goes through a 64 KB banked window into a shadow in guest RAM above 1 MB, which is what the resource is backed with. `tests/run_all.sh gpu` drives it with an ordinary VBE program (`VGPUTEST.EXE`: controller info, mode list, mode set, eight colour bars through the window, read back out of the shadow) **and** checks the host's screenshot of the scanout against what the guest says it drew (`GPUBARS` + `tests/gpu_pixels.py`, which reads the PPM a screendump really is with no Pillow to be missing); `tests/run_all.sh gpu_sync` does the same with the picture presented by the **driver's own timer** (`SYNC=3`), i.e. by a program that presents nothing. The memory comes from the firmware's own map (this rig's E820 sets the carry on its first call and E801 is what answers — `E820TEST.EXE`, `tests/run_all.sh e820`). The device is modern-only, so this reuses the virtio 1.0 transport and the unreal-mode window. The 3D half is *designed in and already in the core* (features, capset probe, contexts, `SUBMIT_3D`, blobs — `docs/virtio-gpu.md` §4) and no 2D path assumes 2D; what is missing is a front end (a Gallium/Venus command-stream client) and a rig with a `virtio-gpu-gl` device, since this host has no 3D device at all (`capsets=0`) | **the device half runs; the DDI is designed, not written** — a **DIB-engine display driver**: 9x's GDI draws into a system-memory DIB and the driver's `BeginAccess`/`EndAccess` realise it, which is the *same* shape as the DOS banked window + shadow, so it is the same command layer in 32-bit.  **The device half of that is written and runs on the machine**: `VGPU9X.VXD` (`win9x/gpu/vgpu9x.c` over the shared command layer `win9x/common/vgpu32.c`) finds the device, brings the modern transport up, probes the format, attaches a page-aligned framebuffer from a page-locked block as a 2D resource's backing, sets scanout 0, draws eight colour bars and re-presents them from a VMM time-out because 9x's VGA driver keeps taking the display back; `tests/win9x_gpu.sh vga` checks the host's screendump against the guest's own `GPUBAR` claims with the *same* `tests/gpu_pixels.py` the DOS test uses, and it **PASSes** with the re-present loop clean (2026-12-25 round 5: the "re-present fails after the first present" that §5.4 had carried since round 2 was the VxD being loaded **twice** by the deploy rig — two `SYS_DEVICE_INIT`, two control queues, one device — and not the driver).  `docs/virtio-gpu.md` §5.5 is what is left: the GDI/DDI (mode list, `BeginAccess`/`EndAccess`, the cursor, the INF) |
| **virtio-9p** (+ virtio-fs, + FAT synthesis layer) | **the host directory is a drive letter** — `dos/common/v9p.c` (9P2000.L, with `Tgetattr`, multi-component walks and the 64-bit readdir cookie) sits under `dos/common/vfs.c` (the "host directory" interface) under `dos/common/vfat.c`, which synthesises a **FAT16 volume** — boot record, two FATs, root directory with VFAT long names — and `dos/9p/v9pfat_drv.c` (`V9PFAT.SYS`) is the block device that hands it to DOS.  `tests/run_all.sh vfat` reads the synthesised sectors back (`VFATRESULT mount=1 build=1 bpb=1 fat=1 dir=1 data=1 lfn=1`); `tests/run_all.sh 9pfat` boots FreeDOS with the driver and DOS's own FAT driver mounts it: `C: cluster 4 bytes/sector 512 total 4085 free 4083 clusters`, with the host share listed.  **virtio-fs** is the second vfs back end: the transport, the interface and the test rig are in place, the FUSE client is not written (`docs/dos-9p.md` §2) | **the same three files, compiled again for 9x** — `V9P9X.VXD` (`win9x/9p/v9p9x.c`) mounts the share over the transitional or modern virtio-9p function, lists it, reads a file by name, synthesises the same FAT16 volume and reads its sectors back (`V9PATRESULT`, the DOS tool's own line): `tests/win9x_9p.sh`.  What 9x does *not* do yet is mount it as a drive letter, and that is not the driver's problem: Windows reaches a volume through `IOS` and a port driver bound to a device instance, and this install enumerates no PCI function (three routes, cheapest first, in `docs/dos-9p.md` §8) |
| virtio-balloon, virtio-snd, virtio-vsock | see the reality check in `docs/ROADMAP.md` (balloon: low value; snd: the SB emulation is the work; vsock: host side may not be available here) | — |

Tools and rigs, all working: `VPROBE`, `VDIR`, `VMAP`, `RNGTEST`, `VNETTEST`,
`PKTTEST`, `SEROUT`, `I13TST`, `V9PTEST`, `VFATTEST`, `VINPUT`, `MOUSTEST`,
`FLATEST`, `E820TEST`, `VGPUTEST`, `CDTEST`, `ASPITEST` (DOS); `tests/run_all.sh`
(a DOS boot per test: probe, blk, scsi, disk4k, cdrom, aspi, rng, i13, vnet,
pkt, v9p, flat, vfat, 9pfat, input, mouse, e820, gpu, gpu_sync),
`tests/win9x_check.sh` (9x build + image check, runs in CI without the DDK),
`tests/win9x_install.py` + `tests/win9x_deploy.py` (the 9x machine and the
driver deploy, both over QMP, both headless), and the 9x driver tests:
`tests/win9x_gpu.sh` (the display, checked against a screendump with the same
`tests/gpu_pixels.py` the DOS test uses), `tests/win9x_9p.sh` (the host
directory), `tests/win9x_input.sh`, `tests/win9x_console.sh`,
`tests/win9x_net.sh`, `tests/win9x_miniport.sh` - with `tests/win9x_run.sh` as
the wrapper that makes sure only one 9x VM holds the disk image at a time.
`tests/media_check.sh` boots the release's **DOS floppy and DOS CD** (the only
test of a boot image that measures anything, and the one that catches an El
Torito catalog that every ISO reader accepts and no BIOS does).

Known limits and open items are listed in `STATUS.md` (driver by driver) and
`docs/ROADMAP.md` (what is worth building next, with effort estimates).
Highlights: the INT 13h hook, the 64K segment ceiling for DOS drivers, the
SeaBIOS/virtio-disk interaction (the DOS rig hot-plugs the disk for it), and
the 9x deploy step above.

## Quick start

```sh
# prerequisites: OpenWatcom, nasm, QEMU, python3, mtools, FreeDOS 1.3 floppy
tools/ci_deps.sh                 # fetches them into ~/tools and ~/dl (no root)
export PATH=$HOME/tools/ow/binl:$PATH
export FD_BOOT=~/dl/fd/144m/x86BOOT.img MTOOLS_DIR=~/tools/sysroot/usr/bin

# DOS: build everything and run the whole test suite (a QEMU boot per test)
tools/build_dos.sh all
tests/run_all.sh                       # or: tests/run_all.sh probe blk input

# Windows 9x: build the miniport (needs the closed 98 DDK, see below)
DDKROOT=~/ddk/win98ddk tools/build_win9x.sh scsi
tests/win9x_check.sh                   # build + check the PE that came out

# the 9x drivers that need no closed DDK at all (own header, generated imports)
tools/build_win9x.sh net               # vnet9x.sys     (NDIS 4.0 miniport)
tools/build_win9x.sh serial            # vscon9x.vxd    (virtio-console)
tools/build_win9x.sh input             # vinput9x.vxd   (virtio-input)
tools/build_win9x.sh rng               # build/vrng9x.vxd

# Windows 9x machine: unpack the locally made base image, then run the deploy
tests/win9x_install.py --restore-base  # images/…xz -> build/win9x.img
tests/win9x_deploy.py --install build/vscsi9x.mpd
tests/win9x_deploy.py --start --hotplug-scsi build/scsi9x.img

# the download bundles: tar.zst + zip per guest, plus installable media -
# a 1.44 MB floppy image and an ISO - with a MANIFEST.txt and the docs in
# each.  The DOS floppy and the DOS CD boot; the 9x ones carry the files.
# (CI makes the same eight files after both builds pass.)
tools/make_release.sh                  # -> build/release/ + SHA256SUMS
```

Three things are deliberately *not* in this tree, because they are not
redistributable: the **Windows 98 DDK** (headers + `scsiport.lib`; point
`DDKROOT` at an unpacked copy), the **Windows 98 SE ISO** (needed only to build
a machine image) and the **installed 98 SE machine itself** - a disk with
Windows on it is a copy of Windows, and the product key of whoever installed it
is inside.  What is published instead is the rig that makes one:
`tests/win9x_install.py` installs 98 SE unattended from a retail ISO (~1 hour
of TCG), `--snapshot` keeps the result as `images/win98se-base.img.xz`, and
every test from then on works on a copy of that file (`--restore-base`);
`images/` is gitignored for this reason.  `docs/RUNBOOK.md` has every
environment variable, path and troubleshooting note, and is the page to read
before a test run.

## Layout

| Path | What is there |
|---|---|
| `dos/scsi/` | the two drivers that are *not* block devices: `VCDROM.SYS` (a CD-ROM for `MSCDEX`: READ LONG, the IOCTL group, the tray commands, 2048 byte sectors) and `VASPI.SYS` (an ASPI manager: the `SCSIMGR$` device, the entry point, the SRB commands, pass-through).  `dos/scsi/README.md` is the map |
| `dos/common/` | the 16-bit core: port I/O and DOS calls (`asm16.asm`), PCI (`pci16.c`), virtqueue (`vq.c`), device discovery (`vdev.c`), the blk / scsi / rng / net front ends, the **virtio 1.0 transport** (`virtio1.c`) and the **unreal-mode MMIO window** (`flat16.asm`), virtio-input (`vinput.c`), the host-directory stack (`v9p.c` / `vfs.c` / `vfat.c`), and the virtio-gpu command layer (`vgpu.c` - 2D and the 3D plumbing) |
| `dos/blk/`, `dos/net/`, `dos/rng/`, `dos/input/`, `dos/serial/`, `dos/gpu/`, `dos/9p/` | the `.SYS`/`.EXE` drivers: block device (`VBLK.SYS`/`VSCSI.SYS` from one source), `VNET.SYS` packet driver, `VRNG$` character device, the resident `VMOUSE.EXE` INT 33h mouse driver, `VIRTCON.SYS`, the resident `VGPU.EXE` VBE display driver (its core is `dos/common/vgpu.c`), `V9PFAT.SYS` |
| `dos/tools/` | the DOS-side test programs |
| `win9x/common/` | the 32-bit core: the transport and the device front ends (`virtio32.c`, `vnet32.c`, `vinput32.c`, `vserial32.c`), the **shared command layer** with DOS (`vgpu32.c` over `dos/inc/vgpu_wire.h`), the DOS-name compatibility layer the 9x 9P build compiles against (`doscompat32.c`), the one place that allocates device-reachable memory (`vxdmem.c`), the VMM service wrappers and the VxD control trampoline (`vmmsvc.asm`, `vxdctl.asm`), and the port I/O helpers (`io32.asm`) |
| `win9x/scsi/`, `win9x/blk/`, `win9x/net/` | the miniports: SCSIPORT (`vscsi9x.c`), virtio-blk (`vblk9x.c`), virtio-net as an NDIS 4.0 miniport (`vnet9x.c`, `.inf`, `ndis9x.def`) and their install files |
| `win9x/inc/srb32.h`, `win9x/common/srb32.c` | the SRB's data buffer as the list of physically contiguous runs a virtio chain can carry (`ScsiPortGetPhysicalAddress()`'s Length is part of the answer), shared by the two storage miniports |
| `win9x/serial/`, `win9x/input/`, `win9x/rng/`, `win9x/gpu/`, `win9x/9p/` | the VxDs: virtio-console (`vserial9x.c`), virtio-input (`vinput9x.c`), the entropy device (`vrng9x.c`, the template all five follow), the display (`vgpu9x.c`) and the host directory (`v9p9x.c`) |
| `win9x/inc/`, `win9x/test/` | 32-bit headers (`v9x32.h`, `vxd9x.h`, `vxdmem.h`, `vgpu32.h`, `ndis4x.h`, `v9p32compat.h`), a minimal VxD used while bringing the toolchain up |
| `tests/` | the DOS harness and suite, the 9x machine rig, deploy rig and checks |
| `tools/` | build scripts, CI dependency fetch, the pitfall linter, PE/mpd inspection tools |
| `docs/` | plan, roadmap, runbook, the DOS packet driver notes, 86Box findings |
| `images/` | where the rig keeps the installed Windows 98 SE base image (`win98se-base.img.xz`) - made locally by `tests/win9x_install.py --snapshot`, gitignored, not distributed |

## Docs

| File | Read it for |
|---|---|
| `docs/RUNBOOK.md` | how to build, install, boot and debug everything — prerequisites, environment variables, the 98 SE image, the QMP tricks, troubleshooting |
| `STATUS.md` | what is verified right now, per driver, with the bugs found on the way |
| `docs/ROADMAP.md` | where the pack stands and what is worth building next (tiers 0-3, effort, q35 story) |
| `docs/win9x-plan.md` | the 9x side in detail: what a 9x storage driver really is, the link recipe, the install, the deploy state |
| `docs/net-dos.md` | the virtio-net front end, the packet driver API, and the 9x NDIS design |
| `docs/dos-mouse.md` | virtio-input from DOS: the 1.0 transport, the unreal-mode window above 1 MB, the event-queue rules the device really has, and the three segment bugs a resident .EXE driver has to get right |
| `docs/dos-9p.md` | a host directory as a drive letter: the 9P additions, the vfs back ends (9P verified, virtio-fs next), the FAT synthesis and its geometry, and what the block driver still owes |
| `docs/virtio-gpu.md` | the display driver: the device and its five measured properties, the DOS VBE provider and its memory hunt, the `INT 08h` chaining bug, the 3D path (capsets, contexts, blobs, where virgl/venus/`d7vk` plug in), and the 9x DIB-engine design |
| `docs/win9x-vxd-load.md` | why 9x loads none of the pack's VxDs: how to make the loader talk, the two file-format bugs that were fixed, every candidate difference that was eliminated on the real machine, and the one question that is open |
| `docs/net-9x.md` | the 9x side of virtio-net in detail: what a 9x NIC driver is, the interface facts and the in-box drivers they were read off, the generated import library, the install, the test |
| `docs/repo-audit.md` | the state of the repository itself (git/remote, builds, what holds up, what was wrong) |
| `docs/86box-virtio-bugs.md` | bugs found in the 86Box virtio device family (the second implementation to test against) |

## CI

`.forgejo/workflows/ci.yml` runs four jobs on every push and pull request:
`dos-tests` (build + `tests/run_all.sh`, **on a `pc`/`q35` matrix** — the
machine type is `MACHINE=` to the suite, so the chipset the pack exists for is
a test and not a claim — with the COM1 logs and screenshots attached),
`sast` (the project's own pitfall linter, **ruff** over the Python with its
rule set in `ruff.toml` - the test rigs are the longest files in the tree, and
`tools/check_linters.py` proves the linter is looking at something - cppcheck,
`gcc -fanalyzer`, shellcheck, a secret scan, and `tools/check_docs.py`, which
fails when a document names a file the tree does not have), `win9x-build` (the
9x build and image check — it links
against `tests/win9x_scsiport_stubs.asm` because public CI cannot have the
closed DDK, and still fails if the miniport is linked in the wrong format or
its entry point loses its name) and `release`, which packs the **download
bundles** — a `tar.zst` and a `zip` per guest, plus a **floppy image** and an
**ISO** per guest so the drivers can be installed on a machine that has neither
tar nor zstd (the DOS floppy and the DOS CD boot), packed by
`tools/make_release.sh` from the same staged tree, with a `MANIFEST.txt` and the
documentation inside each, and the 9x side carries `OEMSETUP.INF` — the one
name 98's *setup* reads off a driver disk, so setup can be given a driver for
the disk it is installing onto — and uploads them; on a tag it attaches them
to the
release too (`docs/RUNBOOK.md` §7).
`tools/check_pitfalls.py` is where every rule that came out of a real bug
lives, each with the reason it exists; `tools/check_images.py` reads back what
the build produced (a `.SYS` *is* a device header at offset 0, an image ends
where its `_resident_end` label says, a `.MPD` is a PE and a `.VXD` is an LE,
and the files *inside* the release media are read back too: the 9x INFs on them
have to declare the class 9x resolves, or the release installs nothing)
and `tools/check_tests.py` checks the suite's own wiring (a name in the
default list with no function behind it fails *silently* - which is what
`t_v9pfat` did).  `tools/sast.sh` runs all of it plus cppcheck over every C
file in the tree and `gcc -fanalyzer` over the ones gcc can parse;
`make check` is lint + build + the whole suite, and `tools/install_hooks.sh`
puts the fast subset in front of a commit.

The 9x *runtime* tests are a separate, dispatch-only workflow
(`.forgejo/workflows/win9x-rig.yml`): each of them boots the installed 98 SE
machine twice under TCG over a 700 MB image, so they belong on a runner that
already has that image (made locally, see above) rather than in the public
matrix.

CI is Forgejo's: the project is developed on a private Forgejo instance and
published here as a mirror, so GitHub runs none of these workflows - there is
deliberately no `.github/` directory.

## License

**GPL-2.0-only** - see `LICENSE`.  Copyright (C) 2026 Celebratedfox9185.

