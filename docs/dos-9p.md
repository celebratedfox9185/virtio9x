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

## 8. The 9x side: one copy of the code, and the wall that is not ours

Windows 98 gets the same host directory from the *same three files*.  There is
no second 9P client and no second FAT synthesis:

```
  win9x/9p/v9p9x.c        V9P9X.VXD   - the 9x driver: find the device, bring
                                          the transport up, hand the client its
                                          message buffers, then prove the
                                          volume the way VFATTEST.EXE does
  win9x/inc/v9p32compat.h             - the DOS names, mapped onto the 9x core
  win9x/common/doscompat32.c          - dbg_*, ci_eq, OWN_PHYS, the device list
  dos/common/v9p.c        \
  dos/common/vfs.c         > compiled a second time, with -fi v9p32compat.h
  dos/common/vfat.c       /
```

`tools/build_win9x.sh 9p` is the target, and what it passes is the whole
difference between the two guests:

| the DOS core says | 16-bit build | 9x build |
|---|---|---|
| `vdev_setup` / `vq_setup` / `vdev_ready` | the legacy transport (dos/common/vq.c) | `v32_setup` / `v32_q_setup` / `v32_ready` - which do *both* transports inside one call |
| `vdev1_*` (under `WITH_MODERN`) | the virtio 1.0 transport | the same `v32_*` calls (the 1.0 case is not a separate arm here) |
| `io_inb(iobase + ...)` | port I/O | `x_inb` (the same instructions, ring 0) |
| `OWN_PHYS(p)` | `phys_of(my_ds, p)` - a segment | `v9p_own_phys(p)` - an offset into the driver's page-locked block |
| `dbg_puts` / `dbg_dec` / ... | the DOS serial logger | the 9x driver's `v9x_log` (COM1) |
| `copy_bytes` / `zero_bytes` / `str_len` / `ci_eq` | dos/common/util.c | `memcpy32` / `memset32` / `strlen32` / doscompat32.c |
| `vdev_count()` / `vdev_get(i)` | dos/common/vdev.c's array | `vx.ndev` / `vx.dev[]` |

Two things are *not* hidden by that table, and both are real properties of the
9x world:

* **the 9P messages are device memory.**  The device reads the request out of
  guest physical memory and writes the reply back into it, so those two
  buffers cannot be the client's own static arrays: a VxD's data has no
  address the device can be given.  The driver takes a page-locked,
  page-contiguous block from `_PageAllocate(PageContig|PageFixed|PageLocked)`,
  cuts the two buffers out of it and hands them in with `v9p_set_buffers()`
  (the `V9P_BUF_FROM_CALLER` half of `dos/common/v9p.c`, which is the one edit
  the shared file needed for a second guest).  A Tversion round trip that comes
  back is the measurement that the addresses were right.
* **a VxD's stack is not a DOS program's.**  `vfs_dir` cursors live on the
  caller's stack because the FAT builder recurses; that is ~430 bytes per
  level, and the driver runs it at `SYS_DEVICE_INIT` - which is fine, but it is
  the reason the checks in `v9p9x.c` are a condensed set rather than the DOS
  tool's whole sector walk.

### What 98 says when it works

`tests/win9x_9p.sh` boots the installed 98 SE twice (once to import the
registry key, once to load the driver) with
`tests/win9x_deploy.py --start --virtio-9p 1`, i.e. QEMU's `-virtfs` on the
same share the DOS tests use, and then reads COM1:

```
V9P9X: virtio-9p at 00:04.00 (legacy transport)
VXD: alloc usealign 0x1F: linear CB739000 physical 00E20000
virtio: physical address 00E20000, page table entry 00E20207 (the page table agrees)
V9P: Rversion msize 4096 version 9P2000.L
V9P: Rattach qid type 80 path 68044500
V9P9X: backend 9P2000.L, tag "host0"
V9P9X: entry 0 hello.txt file 30 bytes
V9P9X: entry 1 two.txt file 13 bytes
V9P9X: entry 2 README.TXT file 12 bytes
V9P9X: entry 3 sub dir 4096 bytes
V9P9X: the share has 7 entries
vfat: 7 entries, 7 clusters used of 4085, volume 16405 sectors (16 per FAT)
V9P9X: volume 16405 sectors, 7 entries, 7 clusters used of 4085, label VIRTIO9X
V9P9X: boot bytes/sector 512 sectors/cluster 4 reserved 1 FATs 2 root entries 512
        total 16405 sectors/FAT 16 media F8 sig 55AA oem VIRTIO9X
V9P9X: fat 2 -> end
V9P9X: root: label VIRTIO9X
V9P9X: root: README.TXT type 20 size 12 clu 4
V9P9X: root: LFN "hello.txt" as HELLO.TXT type 20 size 30 clu 5
V9P9X: root: LFN "sub" as SUB type 10 size 4096 clu 2
V9P9X: data of hello.txt at lba 77: hello from the host 9p share
V9P9X: file hello.txt (30 bytes): hello from the host 9p share
V9PATRESULT mount=1 build=1 bpb=1 fat=1 dir=1 data=1 lfn=1
```

Every one of those lines is a claim, and three of them are worth pointing at:

* the `V9P:` and `vfat:` lines are `dos/common/v9p.c`'s and
  `dos/common/vfat.c`'s *own* - literally the same `dbg_puts()` calls the DOS
  tool makes, reaching COM1 through the compat header's logger - which is the
  point of compiling the same file for the second guest;
* the file's content is printed **twice**, through two different routes: the
  *sectors* the FAT layer hands out (`data of hello.txt at lba 77`, which is
  what a block driver would serve) and the vfs layer by name
  (`file hello.txt (30 bytes)`); both routes read from the host over 9P, and
  both have to agree with the host's copy or `data=0`;
* `V9PATRESULT` is `dos/tools/vfattest.c`'s line, so the same numbers can be
  read out of either guest's log with the same `grep`.

And the line above them all is the one that had to be got right before any of
it could work: `physical 00E20000` is a *physical* address, checked against the
page table, because the two 9P messages are memory the device reads and writes
(see `STATUS.md` on the `_PageAllocate` bug - with the linear address it would
have been `CB739000`, and no Tversion would ever have come back).

### The drive letter: what is missing, and the routes to it

On DOS the drive letter is a *block device*: `V9PFAT.SYS` answers sector reads
and DOS's own enumeration gives it a letter (§5).  On 9x that same answer is
not enough, because Windows reaches a volume through `IOS` and a *port driver
bound to a device instance* - and this machine has no device instance to bind:
the 98 install's `HKLM\Enum` has no PCI branch at all, so CONFIGMG never
starts the virtio function, and the hand-written class node
(`DevLoader=*IOS`, `PortDriver=VSCSI9X.MPD`, `MatchingDeviceId`) sits in the
hive unused (`docs/win9x-plan.md`, `STATUS.md`).  That wall is a property of
the *install and the enumerator*, not of the 9P work: the volume below it is
now proved.

Three ways past it, cheapest first - and each one is worth an experiment
before the next is written:

1. **The DOS driver, one boot.**  Windows 9x still processes `CONFIG.SYS`
   in real mode before it starts, so `V9PFAT.SYS` should be able to give 9x's
   DOS a drive letter.  Whether Windows' *protected-mode* VFAT can then use it
   is the open question, and the answer is in this machine's `IOSUBSYS`:
   `ESDI_506.PDR`, `HSFLOP.PDR`, `RMM.PDR`, `SCSIPORT.PDR` - there is no
   generic INT 13h port driver, so a volume that exists only in real mode is
   visible to a DOS box at best.  One boot answers it (`V9PFAT.SYS` in
   CONFIG.SYS, then `DIR` in a box and `My Computer` in Explorer).
2. **A root-enumerated device node.**  A non-PnP device whose class node names
a port driver is how the in-box floppy controller works (`Enum\Root\*PNP0700`
-> `HSFLOP.PDR`), so the question is whether CONFIGMG will start a device from
a hand-written `HKLM\Enum\Root\<id>\0000` node the way it starts one its own
Add-New-Hardware created.  If it does, `VSCSI9X.MPD` binds (it is already in
`IOSUBSYS`), `DISKTSD` reads the volume's BPB through it and the share becomes
a drive letter - and a 9P miniport would be a second instance of the same
trick.
3. **An IFS file-system driver.**  `IFSMGR_RegisterNet` plus an FSD entry
table is how 9x's network redirectors mount a drive letter, and it needs no
FAT synthesis at all (a 9P walk/read maps straight onto the FSD's find/open/
read).  It is also a much larger contract (VRP/`IO_REQ` structures, the entry
table, the DMD hooks) and it goes against the pack's first rule - which is why
it stays the third option rather than the plan.

The read-only limit of §3 applies to all three: the synthesis refuses writes,
so what 9x would mount is a read-only volume until the `.metadata` work in
`docs/ROADMAP.md` is done.
