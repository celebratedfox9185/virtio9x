# dos/scsi - the SCSI layer above virtio-scsi

Three DOS drivers talk to a virtio-scsi device, and they are three different
DOS interfaces to the same protocol half:

| Driver | What DOS sees | Built from | Test |
|---|---|---|---|
| `VSCSI.SYS` | a **block device** (`disks` → `volumes`, a drive letter, INT 13h) | `dos/blk/vblk_drv.c` with `-DVSCSI_ONLY` | `tests/run_all.sh scsi` |
| `VCDROM.SYS` | a **CD-ROM device driver** for `MSCDEX` (2048 byte sectors, the IOCTL group, the tray commands) | `dos/scsi/vcdrom_drv.c` + `vcdrom_hdr.asm` | `tests/run_all.sh cdrom` |
| `VASPI.SYS` | an **ASPI manager** (`SCSIMGR$`, SRBs, pass-through) | `dos/scsi/vaspi_drv.c` + `vaspi_hdr.asm` | `tests/run_all.sh aspi` |

Everything under them is shared, which is why the two new drivers live in this
directory as thin as they are:

    dos/common/virtio1.c        the virtio 1.0 transport (not used here)
    dos/common/vq.c             the split virtqueue
    dos/common/vscsi.c          the virtio-scsi request/response format, the
                                chain order, the sense/unit-attention retry,
                                scsi_rw_blocks() (the transfer length is in the
                                *device's* block length) and scsi_passthru()
                                (the one pass-through every caller uses)
    dos/common/vdev.c           device discovery (PCI, legacy + modern)
    dos/common/{util,pci16}.c   the rest

`VSCSI.SYS` is still built from `dos/blk/vblk_drv.c`, because a virtio-scsi
target/LUN and a virtio-blk device are both turned into a *disk* and then into
DOS *volumes*.  Only the device scan and the log tag differ between `VBLK.SYS`
and `VSCSI.SYS`.  (This file exists because the empty directory read exactly
like "there is no DOS virtio-scsi driver".)

## What each one does, and what it refuses

**`VSCSI.SYS` — disks, including 4Kn.**  A device's logical block length comes
from READ CAPACITY, and there are three that matter: 512 (the classic disk),
2048 (a CD-ROM, which belongs to `VCDROM.SYS` rather than here) and 4096 (a
"4Kn" disk, which DOS *can* use).  The whole request path counts in the
device's blocks, and DOS is given a **512 byte sector view** of it:

* a request for 512 byte sector `L` reads block `L / (blklen/512)` and hands
  out the slice - one cached block turns eight consecutive sectors into one
  device request;
* a write is a read-modify-write of that block;
* a *volume* whose own BPB says its sectors are larger than 512 is refused with
  a log line.  That is not a device problem: it is measured (STATUS.md,
  2026-12-25 round 6) that the FreeDOS kernel hangs at device init on a FAT
  volume with 4096 byte sectors, so a driver that exposed one would take the
  machine down instead of giving it a drive.

**`VCDROM.SYS` — a CD-ROM.**  DOS has no FAT to mount on a CD, so it reads one
through `MSCDEX.EXE` and a *character* device driver
("MS-DOS CD-ROM Extensions, Hardware Dependent Device Driver Specification"):
the driver reads 2048 byte cooked sectors by logical block number (READ LONG,
command 128), answers a group of IOCTL functions (device header address,
device status, sector size, volume size, media check) and the tray commands,
and reports its unit count in its device header.  That is the whole contract.
What it does *not* do it says so instead of guessing: no raw (2352 byte) reads
and no audio - the device status word reports cooked-only and no audio
capability, and the audio IOCTLs return "unknown command", which is what the
specification allows.  The device name in the header comes from the `/D:`
argument, which is what MSCDEX matches its own `/D:` against.

**`VASPI.SYS` — pass-through.**  ASPI is how a DOS program reaches a SCSI
device it has no driver for (a scanner, a tape, a CD writer), and under MS-DOS
the manager is a device driver that a client connects to by *opening it* and
IOCTL-reading (`INT 21h AX=4402h`) the four bytes of its entry point.  It then
hands the entry point an SRB.  This driver answers `SC_HA_INQUIRY`,
`SC_GET_DEV_TYPE`, `SC_EXEC_SCSI_CMD` (the pass-through itself, through
`scsi_passthru()`), and `SC_RESCAN_SCSI_BUS`, and refuses `SC_ABORT_SRB` and
`SC_RESET_DEV` with a status that says so rather than reporting a reset it did
not perform (every command here completes before the entry point returns, so
there is never an SRB to abort, and a virtio-scsi device reset is the control
queue's task management function, which this driver does not set up).

The entry point takes the SRB far pointer as a C far call leaves it - two words
on the stack above the return address - and accepts *either* word order,
because that is the one thing about ASPI that varies between clients'
compilers.  Each candidate is checked against what an SRB has to look like (a
command code in 0..8, a status byte that is one of the ASPI values) before it
is used.

## One controller, two drivers

`VSCSI.SYS` and `VCDROM.SYS` both want the request queue of the controller they
find, and a virtio-scsi device has several request queues but a *reset* (which
each driver does when it brings a device up) invalidates every queue on the
device.  So on one controller, load one of them; the test rig therefore gives
the CD-ROM its own controller (`--hotplug-scsi cd`).  Serving a disk and a
CD-ROM on the same controller is a real thing to want and the shape of the fix
is known - one driver image with two device headers (a block device and the
MSCDEX character device), which is what the MSCDEX specification itself
describes for a driver that supports several drives - and it is not written
yet.

## What is still missing

* **The same controller for a disk and a CD-ROM** (above).
* **Audio and raw reads on the CD** - refused, not implemented.
* **Targets 8-15 and multiple LUNs per target.**  Targets 0-7, LUN 0, which is
  what a QEMU `virtio-scsi-pci` with a handful of `scsi-hd`/`scsi-cd` devices
  looks like.  (The SRB side takes the LUN from the SRB, so ASPI already
  addresses whatever LUN a client asks for.)
* **`SC_RESET_DEV`/`SC_ABORT_SRB`** - refused with a log line (above); the
  control queue's task management function is what would make them real.
