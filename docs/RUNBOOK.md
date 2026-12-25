# Runbook — building, booting and debugging virtio9x

Everything in this file is what a test run actually needs: the tools and media,
the environment variables, the exact commands, and the traps that cost time
(the FAT geometry, the SeaBIOS/virtio disk, mtools waiting on stdin, a hard
kill of a running 9x).  Read this before running anything for the first time;
`README.md` has the status of each driver and `docs/ROADMAP.md` the plan.

---

## 1. What you need

| Thing | Where it goes | How to get it |
|---|---|---|
| OpenWatcom v2 (`wcc`, `wcc386`, `wlink`, `dumppe`/`dobj`) | `~/tools/ow` (`WATCOM`), `~/tools/ow/binl` on `PATH` | `tools/ci_deps.sh` (GitHub release snapshot) |
| nasm | system | `apt-get install nasm` (or any build) |
| QEMU (`qemu-system-i386`) | system | `apt-get install qemu-system-x86` |
| python3 | system | — (no Pillow: the screenshot checker reads the image itself, see below) |
| mtools (`mcopy`, `mdir`, `mformat`, …) | `~/tools/sysroot/usr/bin` (`MTOOLS_DIR`), or system | `tools/ci_deps.sh` (`.deb` unpacked with `dpkg-deb -x`, no root) |
| FreeDOS 1.3 floppy edition (`x86BOOT.img`) | `~/dl/fd/144m/x86BOOT.img` (`FD_BOOT`) | `tools/ci_deps.sh` |
| **Windows 98 DDK** (headers + `scsiport.lib`) | e.g. `~/ddk/win98ddk` (`DDKROOT`), *not in this tree* | the retail "Windows 98 DDK" CD/self-extractor; it is not redistributable |
| **Windows 98 SE ISO** | `~/dl/win98se.iso` (`WIN9X_ISO`), *not in this tree* | archive.org; product key `K4HVD-Q9TJ9-6CRX9-C9G68-RQ2D3` (`WIN9X_KEY`) |
| **Windows 98 SE machine image** | `images/win98se-base.img.xz` → `build/win9x.img` | made locally, once, on the machine that runs the 9x tests: install from the retail ISO (§5), `--snapshot` it, then `tests/win9x_install.py --restore-base` |
| 86Box (for the conformance runs) | separate checkout | `docs/86box-virtio-bugs.md` |

```sh
bash tools/ci_deps.sh             # everything public, idempotent
bash tools/ci_deps.sh check       # only reports what is missing
export WATCOM=$HOME/tools/ow PATH=$HOME/tools/ow/binl:$PATH INCLUDE=$HOME/tools/ow/h
export FD_BOOT=$HOME/dl/fd/144m/x86BOOT.img MTOOLS_DIR=$HOME/tools/sysroot/usr/bin
export DDKROOT=$HOME/ddk/win98ddk          # only for the 9x drivers
```

No `git lfs` is needed: nothing in this tree is an lfs file.  The 98 SE image
is made locally and gitignored (§5).

---

## 2. DOS side (16-bit, FreeDOS/MS-DOS)

```sh
tools/build_dos.sh all            # or: probe | tools | drv | i13test | vgpu
tests/run_all.sh                  # everything: a FreeDOS boot per test
tests/run_all.sh probe scsi gpu   # a subset
MACHINE=q35 tests/run_all.sh      # the same suite on the modern chipset
```

* `tools/build_dos.sh` emits the drivers (`build/{vblk,vscsi,vrng,vnet,vserial}.sys`),
  the tools (`build/{vprobe,vdir,vmap,rngtest,vnettest,pkttest,serout,i13read,
  e820test,vgputest,flatest,mousetest,v9ptest,vfattest}.exe`) and the resident
  `.EXE` drivers (`VGPU.EXE`, `VMOUSE.EXE` - a display driver and a mouse driver
  are TSRs, not `.SYS` files), and prints each image's size and the headroom
  against the 64K ceiling (a `.SYS` over 64K is silently truncated by DOS, and
  `tools/check_pitfalls.py` fails the build if one shows up).
* Each test builds a FreeDOS boot floppy with the driver and program it needs
  and runs it headless; the COM1 log lands in `build/ci-<test>.log`, the console
  output in `build/ci-<test>.out`.
* The harness (`tests/dos_harness.py`) takes
  `--role blk|scsi|scsi-cd|scsi4k|rng|net|serial|9p|9p1|gpu|input|virtiofs`,
  `--file build/x:NAME`, `--device "vblk.sys DEBUG"` (a CONFIG.SYS line),
  `--autoexec @tests/e2e_blk.txt`, `--disk-copy host:NAME`, `--hotplug-blk`,
  `--hotplug-scsi [hd|cd|4k]`, `--hotplug-net`, `--serial FILE`, `--timeout N`,
  `--qmp PATH`.  `hd` (the default) hot-plugs a 512 byte block disk, `cd` a
  CD-ROM with an ISO the harness builds itself, `4k` a disk whose logical
  blocks are 4096 - which is how the `cdrom`, `aspi` and `disk4k` tests get
  their device.
  `--run` is for the tests with no AUTOEXEC of their own and may hold several
  commands, one per line (`--run $'VPROBE.EXE\nSEROUT.EXE E2E-DONE'`): a run
  ends when a `DONE` line appears on COM1, so ending with `SEROUT.EXE E2E-DONE`
  finishes the test as soon as the guest is done instead of waiting out
  `--timeout`.
* A virtio *disk* is hot-plugged on purpose (`--hotplug-blk`, `--hotplug-scsi`):
  SeaBIOS claims every virtio-blk it finds and our driver's reset then kills
  SeaBIOS's queue.  The firmware never sees the hot-plugged disk.
* `tests/mon.py` is a one-shot QEMU monitor command (registers, disassembly)
  for when a guest hangs.
* Environment overrides: `FD_BOOT`, `MTOOLS_DIR`, `TIMEOUT`, `QEMU`,
  `MACHINE` (the QEMU machine type, `pc` by default; the harness's own flag
  is `--machine`).  CI runs the whole suite on both `pc` and `q35`.
* On q35 a hot-plugged disk or NIC needs a `pcie-root-port` that exists
  *before* the firmware runs, because `device_add` onto `pcie.0` is refused
  with `Bus 'pcie.0' does not support hotplugging`.  `tests/dos_harness.py`
  adds two of them when the machine is q35, and checks every `device_add`
  reply - a hotplug that did not happen now says `HOTPLUG FAILED` instead of
  "hotplugged", which is how a q35 run used to look like a driver bug.
* **A device behind a PCIe port is modern-only unless the rig says otherwise.**
  QEMU defaults `disable-legacy` to `auto`, and for a function behind a PCIe
  root port that means no legacy 0.9.5 interface at all: `info pci` shows
  `1af4:1042` where the DOS drivers know `1af4:1001`.  Every hot-plug
  `device_add` in the harness therefore carries `"disable-legacy":"off"` -
  the rig asking for the function the driver implements, the same way the 9p
  rig asks for `virtio-9p-pci-non-transitional`.
* **The port's I/O window is the guest's job.**  SeaBIOS gives an empty root
  port a bus number but no I/O window (nothing was behind it when it ran), so a
  legacy I/O-BAR device behind it reads 0xFFFF from every register.  The DOS
  scan programs the window itself (`pci_program_bridges()` in
  `dos/common/pci16.c`, `STATUS.md` round 4).  A guest that should *not*
  program it can ask QEMU to reserve one instead:
  `-device pcie-root-port,...,io-reserve=0x1000`.

## 3. Windows 9x side (32-bit)

### Build and check

```sh
DDKROOT=~/ddk/win98ddk bash tools/build_win9x.sh scsi   # -> build/vscsi9x.mpd
bash tests/win9x_check.sh                               # build + verify the PE
bash tests/win9x_check.sh --no-build                    # verify what is there
```

`tools/build_win9x.sh` compiles with `wcc386 -ecd -s` (the DDK's `__stdcall`
convention; nothing else links against `scsiport.lib`), links with
`format windows nt` (a 9x storage driver is a **PE**, not an LE VxD — see
`docs/win9x-plan.md`), and finishes with `tools/mpdpost.py`, which gates the
image and fixes the import module name wlink writes.  Without a DDK,
`tests/win9x_check.sh` links against `tests/win9x_scsiport_stubs.asm` instead
and still checks the PE — that is what CI does.
`python3 tools/dumppe.py build/vscsi9x.mpd` prints what a loader (and a
reviewer) cares about.

### The 98 SE machine

The machine is *kept*, not rebuilt: `images/win98se-base.img.xz` is a fully
installed Windows 98 SE as setup left it, and every test works on a copy of it.
It is *not* in this repository - it is a copy of Windows, 218 MB compressed and
700 MB unpacked - so it is made here, once, from the retail ISO.

```sh
tests/win9x_install.py --restore-base      # images/…xz -> build/win9x.img
tests/win9x_install.py --snapshot          # build/win9x.img -> images/…xz (gitignored)
tests/win9x_install.py --resume            # boot the installed disk (-boot c)
tests/win9x_install.py --start             # boot the setup floppy (fresh install)
tests/win9x_install.py --stop              # quit the VM (its own pid only)
tests/win9x_install.py --shot out.png      # screendump of the console
tests/win9x_install.py --key ret           # one keystroke
tests/win9x_install.py --drive             # the keys the EULA page waits for
```

* `--start`/`--resume` unpack the base image automatically if
  `build/win9x.img` is missing, so a host that already has `images/…xz` needs
  nothing else.  Making that file is the one-time install below.
* Installing from scratch takes ~1 hour of TCG and needs the ISO plus the
  product key; it also needs a click sequence (`--drive` for the EULA, and
  Esc for the dialogs listed in the troubleshooting table).  Only do it to
  make a *new* base image, then `--snapshot` it.
* The disk is an MBR with one FAT16 partition starting at LBA 63; mtools reads
  it as `-i build/win9x.img@@32256`.  Never edit it while the VM is running,
  and `--stop` before anything that writes.

### Deploying a driver into the machine

```sh
tests/win9x_deploy.py --stop --shutdown-keys     # shut the guest down properly
tests/win9x_deploy.py --geometry                 # BPB must be 16x63 (see below)
tests/win9x_deploy.py --install build/vscsi9x.mpd   # IOSUBSYS + .REG + StartUp .BAT
tests/win9x_deploy.py --make-disk build/scsi9x.img  # a 16 MB MBR+FAT16 test disk
tests/win9x_deploy.py --start --hotplug-scsi build/scsi9x.img
tests/win9x_deploy.py --serial --wait 180        # follow COM1 (the drivers log there)
tests/win9x_deploy.py --scan                     # what the guest hive says (pulls SYSTEM.DAT)
```

`--install` copies the `.MPD` to `WINDOWS\SYSTEM\IOSUBSYS` (where
`SCSIPORT.PDR` lives), drops `C:\V9XDEP.REG` with the device-node values
(`DevLoader=*IOS`, `PortDriver=<the .MPD>`, `HardwareID` and friends) and puts
a `.BAT` in the Startup folder that runs `REGEDIT /S` at the next login.
`tests/run_win9x.sh [--deploy]` wraps build + check + deploy + "did the driver
say anything on COM1".

Everything the guest writes is visible without a display: the drivers log to
COM1 (`build/win9x-serial.log`), and `--shot` takes a screendump of the
console.  `--geometry`/`--fix-geometry` check and repair the one thing that
makes the disk unbootable; see below.

* **A hand-started VM after a test boots into ScanDisk, not Windows.**  The
  tests shut the guest down with keystrokes (`stop_guest()` in
  `tests/win9x_*.sh`), so the disk is left unclean; the next machine to boot it
  - your own `--start` - stops at "ScanDisk cannot read from the last cluster on
  drive C ... LBA", waiting for a click, and COM1 stays empty.  That reads
  exactly like a driver that did not load (it cost an hour of probing the
  virtio-input queue).  The tests themselves are immune: every one of them
  starts with `tests/win9x_install.py --restore-base`.  A manual probe has to
  do the same (restore, deploy, boot twice) or `--shot` and click Continue.
* **Ask QEMU what the device thinks**, not just the guest: `x-query-virtio`
  lists the devices and their QOM paths, and
  `x-query-virtio-queue-status {"path": ..., "queue": 0}` gives
  `vring-desc`/`avail`/`used`, `last-avail-idx` and `used-idx` - which is what
  separates "the guest never posted a buffer" from "the buffer is posted and
  the event never arrived" (both are invisible on COM1).

---

## 4. Driving the guest over QMP

| Socket | What it is |
|---|---|
| `/tmp/win9x-qmp.sock` | QMP: `screendump`, `send-key`, `device_add`, `quit`, `human-monitor-command` |
| `/tmp/win9x-mon.sock` | the human monitor: `info registers`, `x/16i ADDR`, `info pci` |
| `build/win9x.pid` | the VM this rig started (never kill by pattern — it matches your own shell) |
| `build/win9x-serial.log` | COM1, where every driver and the deploy `.BAT` writes |

Shutting a running 9x down from the keyboard, because a hard kill risks the
FAT: `Esc` (the "Welcome to Windows 98" window), `Esc` (the monitor wizard),
`Ctrl+Esc`, `u`, `Enter`, `Enter` — `--stop --shutdown-keys` does exactly that,
and the guest then powers the machine off by itself (QEMU exits).  The `u` key
occasionally needs a second try: take a screenshot before the final `Enter`.

---

## 5. Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `Disk I/O error / Replace the disk, and then press any key` at boot, or an install that loops forever on the setup floppy | The volume's BPB geometry disagrees with the BIOS: 98's boot sector computes where IO.SYS is from it, so a volume formatted `-h 255 -s 63` (mtools' old default here) can never boot — QEMU's BIOS reports 16 heads x 63 sectors.  Builds now format 16x63; for an existing image, `tests/win9x_deploy.py --geometry` reports it and `--fix-geometry` corrects the two BPB words and the partition entry's end CHS (the FAT does not depend on the geometry). |
| Boot hangs right after `Booting from Hard Disk...`, screen frozen, no disk writes; `x/16i` at the CPU shows real-mode spinning and `xp /32xb 0x7c00` still holds SeaBIOS code | A virtio hard disk was attached at start-up: SeaBIOS tries to boot every disk it finds and hangs inside its own code before the boot sector.  Attach the drive as an unattached `-drive if=none` and add the controller and disk over QMP after the firmware — `tests/win9x_deploy.py --hotplug-scsi IMG` (the DOS rig does the same with `--hotplug-blk`). |
| A rig command hangs with no output at all, `ps` shows `mmd`/`mcopy` alive | mtools is waiting for an answer on stdin (it asks when a directory already exists).  Every rig call passes `stdin=subprocess.DEVNULL`; if you call mtools by hand, redirect `</dev/null` and use `timeout`. |
| `Error reading FAT / Cannot initialize '::'` | The FAT was damaged by a hard kill of a running 9x (or by killing a half-done mtools write: 9x caches writes, so it must be shut down properly).  Restore the machine from the base image (`--restore-base`) — that is what it is for. |
| Setup waits at a screen with no way forward | The known stops: the **EULA** (`tests/win9x_install.py --drive`), **"You must provide computer and workgroup names"** (fixed for good by MSBATCH.INF's `[Network]` section), **"Enter Windows Password"** (`Enter`), and at *every* boot the **Add New Hardware wizard for "Plug and Play Monitor"** plus the **Welcome to Windows 98** window (`Esc` each). |
| `Windows Setup could not completely install Windows … Safe Recovery` when booting the disk after the text phase | Normal: the text phase finished and the GUI phase has to run.  Boot the disk (`--resume`) and let setup continue. |
| The 9x miniport is in `IOSUBSYS` and in the registry, but COM1 stays empty | IOS does not load a port driver from a hand-written class node — the device instance link is missing.  Install it once through Device Manager with `win9x/scsi/vscsi9x.inf`, diff `WINDOWS\SYSTEM.DAT` before and after (`--scan` pulls it out) and put those keys into the deploy `.REG`.  `docs/win9x-plan.md` ("Where the deploy stands") has the detail. |
| `wlink` says `export and import records not valid for a Windows VxD dynamic link library` | The miniport is being linked as a VxD.  A 9x storage driver is a PE: `format windows nt` + `runtime native=4.0` + `option offset=0x10000`, and the entry needs `#pragma aux DriverEntry "_*"` because wlink cannot name a symbol containing `@`. |
| A test suite passes locally but not in CI | CI has no DDK (`win9x-build` links against the stubs) and no proprietary media; everything in `tools/ci_deps.sh` is public.  The COM1 logs are uploaded as artifacts. |

---

## 6. Where things live, and how to reset

* `build/` — everything generated (gitignored): DOS images and tools, the 9x
  `.mpd`, the working `win9x.img`, logs, screenshots, the QEMU pid file.
* `images/win98se-base.img.xz` - the installed machine (gitignored, made by
  `--snapshot`; not distributed - it is a copy of Windows).  A clean
  machine is one `--restore-base` away; nothing else in the tree needs to be
  preserved between runs.
* `tools/check_pitfalls.py` fails a commit that would track the image at all:
  it is a Windows install, and 700 MB of FAT in every clone forever.
* Static checks without a checkout of media: `bash tools/sast.sh` (pitfall
  linter + the compiler syntax checks + a secret scan).

## 7. Release bundles (the archives and the media a user downloads)

```sh
tools/build_dos.sh all            # what the DOS archive is packed from
tools/build_win9x.sh all          # ... and the 9x one (needs the DDK for the
                                  #     two SCSIPORT miniports)
tools/make_release.sh             # both sides -> build/release/
tools/make_release.sh dos         # just the 16-bit one
tools/make_release.sh upload      # attach them to a Forgejo release (see below)
```

Eight files come out, plus the checksums:

    build/release/virtio9x-dos-<version>.tar.zst     build/release/SHA256SUMS
    build/release/virtio9x-dos-<version>.zip
    build/release/virtio9x-dos-<version>-floppy.img
    build/release/virtio9x-dos-<version>.iso
    build/release/virtio9x-win9x-<version>.tar.zst
    build/release/virtio9x-win9x-<version>.zip
    build/release/virtio9x-win9x-<version>-floppy.img
    build/release/virtio9x-win9x-<version>.iso

The four **media** files are built from the same staged tree the archives are
packed from (`tools/mkmedia.py`), so they cannot drift from it:

* a 1.44 MB **floppy image**.  The DOS one *boots* — FreeDOS plus the drivers,
  with a `FDCONFIG.SYS` that loads them (all except `VIRTCON.SYS`; that driver
  hangs a boot in a machine with no virtio-serial device, so it is on the disk
  with the line commented out and the reason written beside it).  Give it to a
  VM with `qemu -fda`, or write it to a real floppy.  The 9x one is a data
  floppy: 98 cannot boot from a floppy, so it only carries the files;
* an **ISO-9660 CD image**.  The DOS one is bootable too (El Torito: the floppy
  above *is* its boot image), and both carry the documentation in `DOCS/`.

A media build that fails **fails the run** (python3 and mtools are needed, and
for the DOS side the FreeDOS boot image `FD_BOOT`) — a machine that has neither
`tar` nor `zstd` has no other way to get the drivers, so these are part of the
release rather than a bonus.

Each archive holds one top-level directory (`virtio9x-dos-a1fa707/`), so
unpacking one into a scratch directory does not scatter files into it.  Inside:

* the drivers (`VBLK.SYS`, `VSCSI.SYS`, `VRNG.SYS`, `VIRTCON.SYS`, `VNET.SYS`,
  `V9PFAT.SYS`, `VGPU.EXE`, `VMOUSE.EXE` and the tools on the DOS side; the five
  VxDs, the two `.MPD`s, `VNET9X.SYS` and the `.INF`s on the 9x side),
* `MANIFEST.txt` — what this is, the version and the commit, every file with its
  size and hash, the `CONFIG.SYS` / `SYSTEM.INI` lines the drivers want, and a
  list of anything that is *not* in the archive,
* the documentation (`README.md`, `STATUS.md`, `docs/`).

Two things it is deliberate about: the file list is explicit (a `build/*` glob
would sweep up the 700 MB test image, the FreeDOS floppies and every object
file of every run), and a **missing driver fails the run** — `ALLOW_PARTIAL=1`
is the opt-out and it is what the public CI job uses, because a runner without
the closed 98/ME DDK cannot link the two SCSIPORT miniports and `MANIFEST.txt`
says so rather than shipping a bundle that quietly lacks them.  The archives are
reproducible: fixed timestamps, sorted names, no uid/gid, and the manifest's
build time comes from the commit (or `SOURCE_DATE_EPOCH`), so the same commit
packed twice gives byte-identical files.  The media are reproducible for the
same reason and by the same variable: `make_release.sh` exports
`SOURCE_DATE_EPOCH` from the commit, `mkmedia.py` dates every ISO field from
it, and it hands `mformat` the volume serial number - `mformat` makes one up
from the *clock*, two runs in the same second matching and a second apart not,
which is a difference of four bytes and enough to make `sha256sum` a coin
flip.

The version string is `git describe --tags --always --dirty`, so a release is
made by tagging and running the script on that tag.

The media are checked, not assumed: `tools/check_images.py` reads the floppy's
boot record and BPB and dereferences the ISO's El Torito chain (the boot record
descriptor at sector 17, the catalog it points at, the entry's load block).
That is not ceremony — the first version of `tools/mkmedia.py` had the boot
system identifier one byte early, the catalog pointer one byte late and the
boot image's load RBA four times too far into the disc, all of which produce an
image every tool reads happily and no machine boots.

### The CI job

`.forgejo/workflows/ci.yml`'s `release` job runs after `dos-tests` and
`win9x-build` (a broken build must not produce a release), builds both sides,
packs them and uploads the eight files as one artifact.  On a **tag** it also
attaches them to the release on the Forgejo instance the checkout came from
(`tools/make_release.sh upload`, using `FORGEJO_API` / `FORGEJO_TOKEN` /
`FORGEJO_TAG`; an asset of the same name is replaced, so re-running a tag is
safe).

The complete 9x bundle — the one that *has* `VSCSI9X.MPD` and `VBLK9X.MPD` in
it — is packed by `.forgejo/workflows/win9x-rig.yml`, whose runner is the
machine that has the DDK: dispatch it with the `pack` input set.

## The SCSI layer's three faces (2026-12-25)

Three tests boot FreeDOS with one virtio-scsi device, all hot-plugged so the
firmware never claims it (a device the BIOS is driving is one whose virtqueue a
driver reset kills - see `dos/blk/vblk_drv.c`, and the first version of these
tests hung before AUTOEXEC for exactly that reason):

| Test | Device | Driver | Tool | What it proves |
|---|---|---|---|---|
| `scsi` | `--hotplug-scsi` (512 byte blocks, a FAT partition) | `VSCSI.SYS` | `VDIR.EXE` | DOS's own FAT driver mounts it: `free 3569 clusters` |
| `disk4k` | `--hotplug-scsi 4k` (4096 byte blocks) | `VSCSI.SYS` | `VDIR.EXE` | the same, through the block translation: `bytes/sector 512 total 4081 free 4080 clusters` and `HELLO4K..TXT 23` |
| `cdrom` | `--hotplug-scsi cd` (a `scsi-cd` with an ISO the harness builds) | `VCDROM.SYS` | `CDTEST.EXE` | the MSCDEX interface: the IOCTL group answers 2048, READ LONG returns the ISO-9660 volume descriptor (`CD001`, volume `VIRTIO9X-CD`, 24 blocks) and the driver's volume size matches the file system's |
| `aspi` | `--hotplug-scsi` | `VASPI.SYS` | `ASPITEST.EXE` | the ASPI entry point (found by opening `SCSIMGR$` and IOCTL-reading it), HA_INQUIRY in both word orders, GET_DEV_TYPE, and an INQUIRY through `SC_EXEC_SCSI_CMD` |

The device names matter: `VCDROM.SYS` copies its name from the `/D:` argument
(default `VCDROM1 `) and `CDTEST.EXE` opens that name, exactly as MSCDEX does
with its own `/D:`.  `CDTEST.EXE NAME=xxxx` overrides it on the tool's command
line if a CONFIG.SYS line gives the driver a different one.

```sh
tests/run_all.sh cdrom aspi disk4k          # the three
tests/dos_harness.py --hotplug-scsi cd --file build/vcdrom.sys --file build/cdtest.exe \
    --device "vcdrom.sys DEBUG2" --autoexec @tests/e2e_cdrom.txt --timeout 120
```

`DEBUG2` on the device line makes the driver log every request it is given
(`req cmd 3 unit 0`, `ioctl in fn 7 count 4`), which is what says whether a
request that "did nothing" ever arrived - it is how the `drvcall.asm` segment
bug above was found: the driver logged the commands DOS sent and *not* the ones
the tool sent, because the tool died on the way back.

## The display tests (2026-12-25)

`virtio-gpu` is tested from both sides, because a headless guest cannot see its
own screen.  The guest draws eight colour bars through the VBE interface and
prints, for each bar, the point it expects to be that colour (`GPUBAR 1
150,150 255 0 0`); the harness takes a `screendump` at the end of the run and
`tests/gpu_pixels.py` compares the two.

```sh
# the whole 2D path, with an ordinary VBE program driving it
tests/run_all.sh gpu

# the same picture, presented by the driver's own timer: the program presents
# nothing at all, so a picture on the host can only be the driver's doing
tests/run_all.sh gpu_sync

# which memory-map call this firmware implements (the driver's framebuffer)
tests/run_all.sh e820

# by hand: a screendump without a test around it, and the pixel check
tests/dos_harness.py --role gpu --qmp /tmp/qmp-gpu.sock --screendump shot.pnm \
    --file build/vgpu.exe --file build/vgputest.exe --file build/serout.exe \
    --autoexec @tests/e2e_gpu.txt
python3 tests/gpu_pixels.py shot.pnm build/ci-gpu.log
```

Two things worth knowing when reading the output:

* **`screendump` writes a binary PPM (`P6`), whatever you call the file** -
  QEMU picks the format by content, not by extension.  That is why the checker
  reads the image itself instead of using Pillow (which is also why CI needs no
  `python3-pil`): `tests/gpu_pixels.py` decodes `P6`/`P5` and PNG.
* the `--role gpu` device is `virtio-vga` with `-vga none`, so the machine has
  **one** display and the screenshot is exactly our driver's scanout;
  `--role gpu=pci` is the plain `virtio-gpu-pci` function for a guest that is
  expected to have no VGA at all.

The design of the driver, the 3D path and the 9x plan are in
`docs/virtio-gpu.md`.

## virtio-input and the host-directory tests (2026-12-24)

Two of the newer tests do not fit the "boot and read COM1" pattern on their
own, and both have a rig piece:

**virtio-input** (`tests/run_all.sh input` and `... mouse`).  The device is the
one thing a headless guest cannot drive itself, so the events are injected from
the host:

```sh
# the device: everything the event queue delivered, decoded
tests/run_all.sh input

# the resident INT 33h driver, and a program using the DOS mouse API
tests/run_all.sh mouse

# by hand, against a device of your choosing
tests/dos_harness.py --role input=tablet \
    --file build/vinput.exe --run VINPUT.EXE \
    --inject-input abs:x=800 --inject-input btn:left=1
```

The events are sent **only once the guest's own marker line appears**
(`--inject-marker`, default "VINPUT: polling"): an event that arrives before a
buffer is posted is dropped by the device, which is why a wall-clock injection
was a coin flip.

**The unreal-mode window** (`tests/run_all.sh flat`): FLATEST.EXE measures
whether this machine can reach memory above 1 MB from real mode and what a
segment base is worth after the switch, and it also moves bulk memory there
(`flat_copy`/`flat_fill`, which is what a framebuffer move uses).  It prints
`FLATRESULT ok=1 phys=1 rw=1`; a V86 task (DOS under EMM386/DPMI) prints `ok=0`
and refuses, which is the documented limit (`docs/dos-mouse.md` §1).

**A host directory** (`tests/run_all.sh vfat`): the harness's `9p` role is
QEMU's own `-virtfs`, so nothing else is needed.  For virtio-fs, `--role
virtiofs=DIR` starts `virtiofsd` itself (it must be listening before QEMU,
which is the client side of that socket); set `VIRTIOFSD` if the binary is not
at `~/tools/virtiofsd/virtiofsd`, and note that it needs `/dev/fuse`.  The FUSE
client is not written yet (`docs/dos-9p.md` §2), so that role is the rig for
the next step rather than a passing test.

