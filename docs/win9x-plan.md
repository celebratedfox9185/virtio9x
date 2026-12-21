# Windows 9x: where the drivers stand, and what the next step is

## What builds today

* `win9x/common/virtio32.c` - the 32-bit (flat, ring-0) virtio core: PCI
  access, legacy handshake, split virtqueues, and the blk / scsi / rng front
  ends.  Compiles with `wcc386 -bt=nt` against the real 98 DDK headers.
* `win9x/scsi/vscsi9x.c` - the SCSIPORT miniport.  **Compiles** cleanly
  against the 98 DDK (`miniport.h` + `srb.h`).

## The link blocker (vscsi9x.mpd)

A 9x SCSI miniport calls `ScsiPortInitialize`, `ScsiPortNotification`,
`ScsiPortGetUncachedExtension`, `ScsiPortGetPhysicalAddress`, ...  Microsoft's
`scsiport.lib` resolves those **by name through LE import records**, and
OpenWatcom's `FORMAT WINDOWS VXD` has no import support at all:

    Warning! W1062: file .../scsiport.lib(SCSIPORT.SYS): export and import
    records not valid for a Windows VxD dynamic link library

What we found in the DDK that *is* usable:

* `VMM_GetDDBList` and `Get_DDB` (VMM services, device id 1) let a VxD walk
  the device-descriptor chain and find a dynamically loaded VxD such as
  SCSIPORT.PDR, and `INC_WIN98_VMM.INC` documents the DDB layout
  (`DDB_Next`, `DDB_Req_Device_Number`, `DDB_Name[8]`, `DDB_Control_Proc`,
  `DDB_V86_API_Proc`, `DDB_PM_API_Proc`).
* That gives the *device id*, but not SCSIPORT's *service numbers*, so a
  hand written thunk still cannot call `ScsiPortXxx`.

Two ways forward, in order of preference:

1. **Link with the DDK's own linker.** The unpacked 98 DDK contains
   `BIN_LINK.EXE` (Microsoft LINK, which does emit VxD import records) and
   `BIN_ML.EXE`.  We compile with `wcc386` already; only the link step is
   missing.  Wine is not installed here, and there is no root, but the
   `.deb`/`dpkg -x` trick used for mtools and ms-sys works for a wine
   dependency closure as well.
2. **Post-process the LE file**: link without imports with wlink, then add
   the import descriptor table and the import fixups ourselves.  Doable but
   it is binary surgery on an LE we would then have to verify byte by byte.

## What does *not* need any of that

`virtio-rng` only needs VMM services (device id 1, statically known at build
time), so a `vrng9x.vxd` can be produced with wlink today:

* a DDB (`DDB_Name "VRNG9X  "`, an init order, a control proc) and its
  `SYS_DEVICE_INIT` handling (the message numbers are in `vmm.inc`);
* the rng queue in the VxD's own page-locked data (one queue, ~8K after the
  page-aligned slot, so it fits inside the VxD image - unlike the DOS side,
  a VxD has no 64K limit);
* an INT 2Fh multiplex for ring-3 clients ("give me N random bytes"), which
  is how VxDs have always exported services without a DLL.

## Test rig

`tests/win9x_install.py` builds a 700 MB image, partitions it on the host
(with `tools/mbr.asm` as boot code - a partition table alone is not a bootable
disk), runs setup unattended from the CD with an `MSBATCH.INF` carrying the
product key, and drives the few dialogs setup insists on over QMP
(`--drive` accepts the EULA).  `--resume` boots the installed disk, which is
also how an interrupted install is continued.  Product key for the archive.org
98 SE ISO: `K4HVD-Q9TJ9-6CRX9-C9G68-RQ2D3` (the ME ISO's advertised key is
rejected by ME setup itself).
