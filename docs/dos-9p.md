# A host directory as a drive letter (virtio-9p, virtio-fs, and the FAT layer)

Status date: 2026-12-24.  What exists, what was measured, and what is left.

The pack's first rule is "a block device underneath beats a filesystem driver":
whatever produces bytes is presented as sectors, and DOS's own FAT driver turns
that into a drive letter.  `docs/ROADMAP.md` (tier 2) applies the rule to a host
directory: serve a *synthesised FAT16 volume* whose sectors come from the host
over virtio-9p, and DOS mounts a folder as `C:` without knowing anything about
9P.

That is now three layers, and each of them is in the tree:

```
  dos/9p/v9pfat_drv.c    V9PFAT.SYS    - the DOS block device: the drive letter
  dos/tools/vfattest.c   VFATTEST.EXE  - reads the synthesised sectors back
  dos/common/vfat.c      the FAT synthesis (geometry, FAT, directories, LFN)
  dos/common/vfs.c       "what is in this directory / give me bytes", with a
                         back end per protocol
  dos/common/v9p.c       9P2000.L over the virtqueue (dos/common/vq.c legacy,
                         dos/common/virtio1.c modern)
```

## 1. The 9P client grew three things

`dos/common/v9p.c` already existed (attach, walk, open, read, readdir, clunk).
The FAT layer needed three more, and each one turned up something worth
writing down:

* **`Tgetattr`** - the size and the modification time of an entry.  A 9P
  readdir dirent carries a *type* (file/directory) but no size, so every entry
  is stat'ed once at bring-up.  The 9P2000.L stat structure is fixed-layout,
  and the payload starts **7 bytes into the reply** (size[4], type[1], tag[2]);
  reading `st_size` at payload offset 49 - which is right - from the start of
  the reply buffer is what made every file come out zero bytes long for a
  while.
* **multi-component walks.**  9P2000 lets one `Twalk` carry up to 16 name
  elements, which is both fewer round trips and the only form that works
  against QEMU's virtfs: **a walk in place (`newfid == fid`) and a walk *from an
  open fid* are both refused with `EINVAL`**.  So "deeper/inner.txt" is one
  `Twalk` from an unopened root fid, and the fid pool is what makes it possible
  (`vfs.c` hands out fids from a small pool, because a directory cursor nests
  while the parent's is still open).
* **the readdir offset is an opaque 64-bit cookie**, not a byte count: the
  values in a six-entry directory look like `0x0FFCE669E20F097A`, and the
  cookie an entry came with has to go back verbatim.  Passing only the low 32
  bits - the obvious reading of "offset[8]" - makes the last entry of every
  directory repeat forever.

## 2. The VFS layer, and the second back end

`dos/common/vfs.c` is deliberately small - mount, open/next/close a directory,
open/read/close a file - because it has to look the same for two protocols:

| back end | device | transport | state |
|---|---|---|---|
| `9P2000.L` | virtio-9p (0x1009, transitional) | legacy 0.9.5 **or** modern 1.0 | **verified**, in the suite as `tests/run_all.sh vfat` |
| FUSE (virtio-fs) | vhost-user-fs-pci (0x105A, modern only) | modern 1.0 | **not written yet** - the interface, the transport and the test rig are in place |

For virtio-fs, what exists today: the harness has the role and starts the
daemon (`tests/dos_harness.py --role virtiofs=DIR`, which runs `virtiofsd
--socket-path … --shared-dir … --sandbox none` and then `-device
vhost-user-fs-pci,chardev=…,tag=hostfs`), the modern transport it needs is the
same `dos/common/virtio1.c` the mouse driver uses, and the place the client
plugs in is the `vfs_be` table in `vfs.c`: a FUSE INIT handshake, `LOOKUP`,
`GETATTR`, `OPENDIR`/`READDIR`, `OPEN`/`READ`, and the same 64-bit-nodeid
discipline.  virtiofsd 1.13.2 is fetchable here and `/dev/fuse` exists, so the
test can be a real one - it is the client code that is missing, not the rig.

## 3. The FAT synthesis (dos/common/vfat.c)

`vfat_build()` walks the share once and builds an index: for every entry a name,
an 8.3 alias, its parent, its size, its first cluster and how many clusters it
owns.  Everything else is *generated on demand* from that index, sector by
sector, which keeps the whole thing inside a DOS driver's 64K segment:

```
sector 0                boot record + BPB
FAT 1 and FAT 2         one chain per file and per subdirectory
root directory          32 sectors, 512 entries
data area               subdirectory content, and file content
```

The choices that matter, and why:

* **FAT16, with enough clusters to *be* FAT16.**  DOS decides the FAT type from
  the cluster count, and anything under 4085 clusters is read as FAT12 - so the
  volume advertises **4085 clusters (about 8 MB)** even when the share holds one
  small file.  The data area is synthesised, so the size costs nothing; the tool
  prints the geometry and the range is now part of the test.
* **4 sectors per cluster** (2 KB) and two FATs - the standard shape for a
  volume this size, which is what makes it look ordinary to DOS.
* **Stable cluster runs.**  Clusters are handed out in index order, and the
  index follows the host's readdir order, so a directory that does not change
  gets the same layout on every boot - the concern from `docs/ROADMAP.md`, where
  DOS caching cluster numbers would break a layout that moves.  Read-only is
  what makes that honest: nothing is written back, so nothing can drift.  (A
  host directory that changes between boots still shifts the layout; the
  `.metadata` file of the roadmap is the answer for the read-write case.)
* **Long names as VFAT entries.**  A name that is not exactly the uppercase
  8.3 form gets long-name entries (chunks of 13 UTF-16 characters, stored in
  reverse order, with the checksum of the *stored* 11 bytes - checksumming
  "BASE.EXT" instead of the padded 8+3 field is a silent corruption).  The alias
  is derived deterministically, DOS-style `~1` disambiguation included.
* **Read-only.**  Writes answer "write protected".  The read-write step needs
  the dirty-cluster bitmap, the extents and the metadata records of the
  roadmap; pretending to accept writes would be worse than refusing.

## 4. What is verified, and how

`tests/run_all.sh vfat` boots FreeDOS with a host share that has two levels of
subdirectories, long names and a plain 8.3 name, and reads the *synthesised*
sectors back through the same path the block driver will:

```
VFATTEST: backend 9P2000.L, tag "host0"
vfat: dir \sub\
vfat: dir \sub/deeper\
vfat: 7 entries, 7 clusters used of 4085, volume 16405 sectors (16 per FAT)
VFATTEST: entry 1 hello.txt (HELLO.TXT) file 30 bytes, clu 5+1
VFATTEST: boot bytes/sector 512 sectors/cluster 4 reserved 1 FATs 2 root entries 512
VFATTEST: total sectors 16405 sectors/FAT 16 media F8 sig 55AA oem VIRTIO9X
VFATTEST: fat 4 -> end
VFATTEST: root: label VIRTIO9X
VFATTEST: root: README.TXT type 20 size 12 clu 4
VFATTEST: root: LFN "hello.txt" as HELLO.TXT type 20 size 30 clu 5
VFATTEST: root: LFN "sub" as SUB type 10 size 4096 clu 2
VFATTEST: data of README.TXT at lba 73: plain name
VFATRESULT mount=1 build=1 bpb=1 fat=1 dir=1 data=1 lfn=1
```

Each of those lines is one claim the block driver depends on: the boot record
is one DOS will mount, the FAT chains match the index, the directory entries
carry the sizes and clusters DOS will read, the long names survive the round
trip, and a file's bytes come back through the ordinary read path.

## 5. The drive letter: V9PFAT.SYS

`dos/9p/v9pfat_drv.c` is the block device driver that hands the synthesised
volume to DOS, and DOS's own FAT driver does the rest.  `tests/run_all.sh
9pfat` boots FreeDOS with a host share, `device=v9pfat.sys DEBUG` and a `VDIR C`:

```
V9PFAT: one volume, 16405 sectors, 2 entries, label VIRTIO9X
V9PFAT: first drive letter C
C: cluster 4 bytes/sector 512 total 4085 free 4083 clusters
      HELLO... 30  [attr 20]
      TWO...   13  [attr 20]
```

Read that as: DOS mounted the volume (the geometry is the one `vfat.c`
computed), `AH=36h` walked **our FAT** and found 4083 of 4085 clusters free
(4085 - the two files), and the directory it lists is the host share, with the
sizes the 9P client read from the host.  The host directory is `C:`.

Three things about the driver are worth knowing:

* **It asks for a modern-only virtio-9p function**
  (`virtio-9p-pci-non-transitional`; the harness role is `9p1=DIR`).  A
  transitional function's queue cannot be shrunk - writes to the queue size
  register are ignored by QEMU - so its ring is 29 KB, and this driver also
  carries the 9P buffers, the FAT index and the synthesis: it fits a 64K
  segment only when the ring is the 6 KB one the modern transport allows
  (`V9PFAT.SYS` is 60,613 bytes, 4.9 KB of headroom).  A legacy build needs the
  ring from somewhere else.
* **No INT 13h hook**: a synthesised volume has no BIOS drive to take over.  It
  is a DOS block device and nothing else.
* **Writes are refused** ("write protected"), which is what the volume is.

One display detail is still open: the names in that `VDIR C` listing come out
as `README.T.XT`.  The *entries* are right (`VFATTEST` decodes them from the
raw sector, long names included) and DOS resolves the files - sizes and free
clusters are exact - so this is the 8.3 name the kernel hands back in the DTA
being printed past its eleven bytes.  It is a one-tool fix, written down here
rather than left as a surprise.

## 6. What is left

1. **Writes** - the read-write step with the `.metadata` records of the
   roadmap, which is also what makes the volume safe to mount on a machine that
   expects to write.
2. **A legacy-transport build of the driver** (section 5's first note): the ring
   has to come from DOS memory at INIT, or from a second driver.
2. **virtio-fs** (section 2): the FUSE client, as the second back end.
3. **The Windows 9x side for free** - once the 9x miniport links, this is *still
   just a disk*: the same synthesised volume, the same driver code.
4. **A bigger index.**  `VFAT_MAX_ENT` is 48 entries and the depth limit is 3:
   both are "what fits a 64K driver next to its rings", and both are reported
   with a clear message rather than silently presenting half a share.

## 7. Running it

```sh
tools/build_dos.sh vfat            # VFATTEST.EXE (9P + vfs + vfat)
tools/build_dos.sh v9pfat          # V9PFAT.SYS (the same three + the driver)
tests/run_all.sh vfat              # the synthesis, read back sector by sector
tests/run_all.sh 9pfat             # the volume DOS mounts, as drive C:
tests/dos_harness.py --role 9p=/some/dir \
    --file build/vfattest.exe --run VFATTEST.EXE     # against your own directory
```

The 9P device can be transitional or modern: the harness's `9p` role uses
QEMU's `-virtfs`, and `-device virtio-9p-pci-non-transitional` exercises the
same client over the 1.0 transport.
