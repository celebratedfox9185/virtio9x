# 86Box virtio devices: bugs found while writing the guest drivers

Found while writing the DOS (and later Windows 9x) virtio guest drivers
against the 86Box virtio device family (PR 86Box#10137, branch `virtio` of
`celebratedfox9185/86Box`).  Kept in one file so they can be tracked
separately from the guest-driver work here.

Status as of 2026-12-21: item 1 open, item 2 **fixed**, items 3-5 verified
correct / not-a-bug (kept so they are not "fixed" in the wrong direction
later).

## 1. Legacy PCI device IDs are not the standard ones  (OPEN)

86Box uses `0x1000 + <virtio 1.0 type>` as the PCI device ID
(`src/device/virtio/virtio.c`: `VIRTIO_PCI_LEGACY_ID + vdev->device_type`,
with `device_type` = `VIRTIO_ID_BLOCK` = 2, `VIRTIO_ID_SCSI` = 8,
`VIRTIO_ID_RNG` = 4, ...):

| Device | 86Box | Legacy spec / QEMU |
|---|---|---|
| net | 0x1001 | 0x1000 |
| blk | 0x1002 | 0x1001 |
| balloon | 0x1005 | 0x1002 |
| scsi | 0x1008 | 0x1004 |
| rng | 0x1004 | 0x1005 |

The virtio 0.9.5 legacy numbering is net=0, block=1, balloon=2, console=3,
scsi=4, rng=5 (so blk is 0x1001 and rng is 0x1005) and has nothing to do with
the 1.0 type numbers.  Consequences: a driver that identifies devices by PCI
device ID (the usual legacy approach) takes the 86Box `virtio-blk` for a
balloon device and the 86Box `virtio-rng` for a SCSI controller; a BIOS or an
option ROM that keys off the device ID would do the same.

Our drivers identify the type by the PCI **subsystem** device ID (offset
0x2E), which 86Box sets to `device_type` and which is what the spec
prescribes for transitional devices, so they work either way - and so does
Linux (`virtio:d00000001/2/4/5/8` modaliases).  The device IDs are still
non-standard and worth fixing: they are what a real BIOS or a legacy-only
driver keys off.

Fix: use the legacy numbering for the PCI device ID and keep the 1.0 type for
the subsystem ID, i.e. a `legacy_id` field next to `device_type`.

## 2. `virtio_scsi.c`: CDB copy could overflow its buffer  (FIXED)

Was:

```c
#define VIRTIO_SCSI_REQ_HDR 19
...
    if (req_len > VIRTIO_SCSI_REQ_HDR)
        memcpy(cdb, &req[VIRTIO_SCSI_REQ_HDR], req_len - VIRTIO_SCSI_REQ_HDR);
```

with `uint8_t cdb[VIRTIO_SCSI_CDB_SIZE]` (32 bytes).  A driver is free to
send more than 19 + 32 = 51 bytes (padding the request is common: QEMU
accepts larger request buffers, and its own comment in
`hw/scsi/virtio-scsi.c` says old BIOSes left padding after the header), so
`req_len - 19` bytes went into a 32 byte stack array.

Fixed in commit `5a5eed79` ("virtio: fix the scsi request layout, the notify
register and the used ring"), which clamps the copy to
`VIRTIO_SCSI_CDB_SIZE` and skips the remaining padding with
`virtio_chain_skip()`.  Verified in the tree: the clamp and the skip are both
there, and our DOS driver (which sends exactly 51 bytes) and a padded request
both work.

## 3. Request/response layout - verified correct, do not "fix"

The layout the spec prescribes (5.6.6.1) is what 86Box implements, including
the `status_qualifier` that many stale descriptions of the interface leave
out:

* request: `lun[8]` at 0, `tag` (le64) at 8, `task_attr` 16, `prio` 17,
  `crn` 18, `cdb` at 19;
* response: `sense_len` (le32) at 0, `residual` at 4, `status_qualifier`
  (le16) at 8, `status` at 10, `response` at 11, `sense` at 12.

This matches `include/uapi/linux/virtio_scsi.h` and QEMU's
`include/standard-headers/linux/virtio_scsi.h`, and the data-IN buffers come
*after* the response buffer (the response is the first device-writable
buffer).  Noted here so that it is not "fixed" in the wrong direction.

## 4. Queue size is read-only on the legacy interface (as in QEMU)

`virtio_legacy_write()` has no case for 0x0C, so a guest cannot shrink the
queue; both 86Box and QEMU report 1024 descriptors, which forces a legacy
driver to allocate the full ring (~28K with the used ring on the next 4K
boundary).  This is spec-conformant behaviour, not a bug - but it is why the
DOS driver image is close to the 64K limit, so allowing a smaller queue size
(some hypervisors accept the guest's value) would be a useful extension.

## 5. PIRQ router left unprogrammed (pre-existing, affects all PCI cards)

Seen when testing the Linux guest: on the tested machines the firmware leaves
the PIIX4 PIRQ router unprogrammed (`pci_irqs[]` stays 0xff), so an
ACPI-aware guest gets no PCI INTx at all.  Not virtio specific, but a virtio
driver that wants to be interrupt driven rather than polled hits it
immediately; the guest drivers here poll the used ring, so they are
unaffected.
