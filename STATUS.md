# virtio9x - status (2026-12-21)

Guest drivers for VirtIO devices (blk / scsi / rng) for FreeDOS, MS-DOS and
Windows 95/98/Me.  Everything below lives in `~/win98/virtio9x`.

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

1. **INT 13h hook** (opt-in via `/I13`): hangs the guest.  It also hangs a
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
  The 9x NDIS miniport is still to do (design in `docs/net-dos.md`).

## Not started

* `VSCSI.SYS` and `VRNG.SYS` (their front ends are written and verified by
  VPROBE, but there is no .SYS wrapper yet; `VBLK.SYS` already contains a SCSI
  scan path, so most of the work is the wrapper).
* Windows 95/98/Me: the pieces are in place and the miniport *compiles*.
  - The real **Windows 98 DDK** is unpacked in `~/ddk/win98ddk` (from the
    `win98ddk.exe` self-extractor: `inc/{miniport,scsi,scsiport,srb,ndis,
    ntddscsi}.h`, `lib/scsiport.lib`, plus the DDK's own VxD `.inc` headers
    and NDIS sample sources).  It is not redistributable, so it lives outside
    this tree; the build takes `DDKROOT`.
  - `win9x/scsi/vscsi9x.c` (SCSIPORT miniport) now compiles cleanly against
    the real 9x headers: the 9x `PORT_CONFIGURATION_INFORMATION` has no
    `SrbType`/`AddressType`/`MaximumNumberOfLogicalUnits`, no
    `HwAdapterControl`/`HwAdapterState` entry points, `ScsiPortGetPhysical-
    Address` returns a `LARGE_INTEGER` struct, and `PHW_FIND_ADAPTER` returns
    `ULONG` while `PHW_INITIALIZE` returns `BOOLEAN`.
  - Linking still needs: 32-bit `x_inb/x_outb` helpers in `virtio32.c`
    (Watcom intrinsics), the `DriverEntry` export/entry naming, and the
    `ScsiPort*` imports.  Microsoft's `scsiport.lib` stubs are rejected by
    wlink ("export and import records not valid for a Windows VxD dynamic
    link library"), so the plan is to write the SCSIPORT service thunks
    ourselves from the DDK's `scsiport.inc` service numbers (VxD calls are
    `int 20h` with the device ID and service offset) - the same thing the MS
    import library does.
  - Test rig: `tests/win9x_install.py` (host-partitioned 700 MB image + an
    unattended `MSBATCH.INF`, driven over QMP).  Win98 SE install works; the
    Windows ME ISO on archive.org advertises a product key that its own setup
    rejects, so ME is parked until a valid key is at hand.
