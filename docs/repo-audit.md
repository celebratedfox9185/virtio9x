# Repo audit - 2026-12-23

A pass over `~/win98/virtio9x` to answer "is what is in here what it says it
is?", before adding to it.  Everything below was checked on the machine, with
the command that checks it.

## Git and the remote

| Check | Result |
|---|---|
| `git log --oneline` | 33 commits, `4a7b41b docs: the 9x registration survives a boot; IOS still does not load it` at the top |
| `git status --short` | clean (before this round's work) |
| `git remote -v` | `upstream the private upstream repository` |
| `git ls-remote upstream` | `refs/heads/master = 4a7b41b...` - **the local tree and the Gitea repository were in sync** |
| `git config user.name/email` | `Celebratedfox9185` / `celebratedfox9185@users.noreply.github.com` - the pseudonym rule holds (and is in `~/.gitconfig`, so no per-command overrides) |
| `git lfs env` | endpoint `the private upstream forge's LFS endpoint`; `images/win98se-base.img.xz` is the only lfs file (218 MB on disk) |

## Does it build, and does it still pass?

| Check | Result |
|---|---|
| `tools/build_dos.sh all` | builds: VBLK/VSCSI (`63093` bytes, 2443 headroom), VRNG (`51025`, 14511), VSERIAL (`52627`, 12909) |
| `tests/run_all.sh` | **7 passed, 0 failed** (probe, blk, scsi, rng, i13, vnet, pkt) on 2026-12-23 |
| `bash tests/win9x_check.sh` | `win9x_check: ok` - the SCSI and blk miniports link against the real 98 DDK into PE32 images, the entry point keeps its name, the imports are undecorated, and the CI stub path links without the DDK |
| `bash tools/build_win9x.sh net` | (added in this round) builds with **no DDK at all**, and `dumppe --check` accepts the image |

The DOS suite of this audit run: `=== 7 passed, 0 failed ===` (probe, blk,
scsi, rng, i13, vnet, pkt), raw log `/tmp/dos_suite.log`.

## What the tree claims, and what holds up

* **"The DOS drivers are verified."**  The status file's evidence is a real
  FreeDOS boot with results on COM1 (`RESULT blk=1 scsi=1 rng=1`,
  `C: cluster 4 bytes/sector 512 total 3570 free 3568 clusters`, ...), and the
  suite reruns it.  Holds.
* **"The 9x storage miniport links but IOS does not load it."**  `build/`
  contains the linked `vscsi9x.mpd`/`vblk9x.mpd` and the last commit is exactly
  that finding, with the hive dumps that led to it.  Holds - and it is still
  the open item: nothing in this round changed it.
* **"The 9x VxD does not log on COM1."**  `STATUS.md` says `vrng9x.vxd` is
  built and deployed but silent.  This round found a concrete reason (below).
* **"Windows ME is parked, MS-DOS 6.22 has never been booted."**
  `~/dl/winme.iso` and `~/dl/en_msdos622.zip` are there; FreeDOS is the only
  DOS that has ever been booted.  Holds.

## The environment, which turned out to matter

* The **full Windows 98 DDK CD is unpacked flat** in `~/dl/ddk98` (5633 files:
  `INC_WIN98_*.H`/`.INC`, `SRC_NET_NDIS3_*` samples, `LIB_I386_FREE_*.LIB`,
  the CABs).  The `~/ddk/win98ddk` tree the build script points at is only the
  part the self-extractor produced (`inc/` + `lib/scsiport.lib`).  The CD is
  where `INC_WIN98_EFILTER.H` (the EthFilter prototypes) and
  `INC_WIN98_VMM.INC` (the VMM service table with its numbering) come from, and
  both were needed this round.
* `llvm-dlltool`, `lld-link`, `llvm-lib` are installed - and none of them can
  produce an import library wlink will read (tried; see `tools/mkimplib.py`).
* `7z` reads the Windows 98 SE ISO and the DDK's CABs, which is how the in-box
  drivers, INFs and `NDIS.VXD` were examined *as shipped*.
* **The 9x machine's registry is stored compressed** (`SYSTEM.DAT` begins
  `CREG`), so `tools/dumphive.py` (regf) cannot read it offline; the rig greps
  the raw file for strings (which works, the names are plaintext) or has the
  guest export it with `REGEDIT /E`.
* A stale `build/win9x.pid` was left behind by an earlier run with no VM
  running; the rig's `--start` stops what it finds first, so this is cosmetic,
  but it is why the audit looked for a live `qemu-system-i386` rather than
  trusting the file.
* The machine's **network stack is installed** even though no NIC was ever
  present: its registry contains `ndis.vxd`, `vip.386`, `vnetbios.vxd`,
  `NetClient`, `NetTrans` and 37 `StaticVxD` values.  That is what makes the
  NDIS miniport testable on it at all.

## The one thing that was wrong

`win9x/rng/vrng9x.c` set `DDB_Control_Proc` to a **C function**.  VMM does not
call that field as a C function: it is a VxD *procedure* (registers, plain
`ret`, the answer in `eax`), so the driver's C prologue read arguments from a
stack VMM never wrote and its `ret 16` popped VMM's frame away.  A VxD that
loads but never says anything on COM1 is exactly what that looks like, which is
what the status file had recorded.  `win9x/common/vxdctl.asm` is the trampoline
that fixes it (and every VxD in this tree now links it); the same review turned
up a second thing worth checking on a real boot: the DDB's initialiser stores
the trampoline's *offset inside its object* (`0xc3`), which is only correct if
the loader applies an LE fixup to that field - the test in
`tests/win9x_console.sh` answers it.

## Audit log

    tools/build_dos.sh all            ok
    tests/run_all.sh                  (below)
    tests/win9x_check.sh              win9x_check: ok
    git ls-remote upstream            in sync with the local master


## What the audit turned up after it had started (same day)

Two findings, both from running things rather than reading them, and both
written up where they belong:

1. **A static VxD on 98 is loaded from the registry, not SYSTEM.INI.**  Every
   earlier VxD attempt named the file in `[386Enh]`; `C:\BOOTLOG.TXT` (which
   lists every VxD the system loads) did not mention it at all.  The hive's 37
   `StaticVxD` values under `Services\VxD\*` are where they live now -
   `tests/win9x_deploy.py --services-vxd` writes that form.  See
   `docs/win9x-plan.md`.
2. **A 98 boot with the virtio-net device node in the hive fails** with
   `Windows protection error` before the desktop, while `ndis.vxd` itself loads
   and initialises successfully and the miniport's `DriverEntry` is never
   called.  The rig can now bisect it (`--install-net-file`, `--net-no-enum`).
   See `docs/win9x-plan.md`.
