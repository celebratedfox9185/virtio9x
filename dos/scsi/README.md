# dos/scsi - why this directory has no source of its own

There *is* a virtio-scsi driver for DOS.  It is `VSCSI.SYS`, and it is built
from the **same source as `VBLK.SYS`**:

    tools/build_dos.sh drv              # builds VBLK.SYS and VSCSI.SYS
    tools/build_dos.sh vscsi            # only VSCSI.SYS

    dos/blk/vblk_drv.c                  one source, two drivers
      -DVSCSI_ONLY                      VSCSI.SYS: scans virtio-scsi only
      (no define)                       VBLK.SYS:  scans virtio-blk only

The only thing that differs between the two images is the device scan
(`WANT_BLK()` / `WANT_SCSI()` in `dos/blk/vblk_drv.c`) and the log tag
(`V9X_TAG`), because everything above the scan is the same: a virtio-blk
device and a virtio-scsi target/LUN are both turned into a *disk* (a
partition table, an INT 13h drive number) and then into DOS *volumes* (one
per partition, with the BPB out of its own boot sector, which is what DOS's
own FAT driver mounts).  The protocol halves differ and live where they
belong:

    dos/common/vblk.c   virtio-blk requests (a 16 byte header + data)
    dos/common/vscsi.c  virtio-scsi requests (a 51 byte request + a 108 byte
                        response, with the sense/unit-attention retry)

So this directory is empty on purpose - and it is kept (as this file) because
"there is no `dos/scsi/` source" reads exactly like "there is no DOS
virtio-scsi driver", which is the wrong conclusion.  `tools/build_dos.sh drv`
builds both images, and `tests/run_all.sh scsi` boots FreeDOS with `VSCSI.SYS`,
reads a file off a hot-plugged virtio-scsi disk through DOS's FAT driver, and
checks the result on COM1 (`VSCSI: virtio scsi driver`, `free 3569 clusters`).

## What it does not do

* **No ASPI** (`ASPI4DOS`/`ASPI2DOS`/`ASPI8DOS`).  There is no SCSI
  pass-through layer, so a DOS program that talks to a scanner, a tape drive
  or a CD writer through ASPI cannot reach a virtio-scsi device.
* **No CD-ROM.**  DOS reads a CD-ROM through `MSCDEX` and a device driver that
  answers 2048 byte blocks and `IOCTL` audio/`TOC` requests; this driver is a
  512 byte sector block device.  A virtio-scsi CD-ROM is therefore *refused*
  rather than exposed wrongly: `scsi_read_capacity()`'s block length is checked
  against 512 and a device with another block length is skipped with a log line
  (`blocks are 2048 bytes, not 512: skipped`).  Before that check the driver
  would have asked for n blocks and sized its buffer for n*512 - the device
  would return the first quarter of each 2048 byte block, i.e. a drive whose
  contents are silently wrong.
* **No target 8-15 / multiple LUNs per target.**  Targets 0-7, LUN 0, which is
  what a QEMU `virtio-scsi-pci` with a handful of `scsi-hd`/`scsi-cd` devices
  looks like.

The Windows 9x side is the other half of the same picture and *does* have its
own file, because there the driver is a SCSIPORT miniport rather than a block
device: `win9x/scsi/vscsi9x.c` (`docs/win9x-plan.md`, and
`win9x/blk/vblk9x.c` for the virtio-blk twin).
