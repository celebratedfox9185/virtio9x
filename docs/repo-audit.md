# Repo audit - 2026-12-23, re-run 2026-12-25

**This is the published mirror, and it is a mirror.**  The project is developed
in a private tree; what is published here is the same repository with three
things taken out of it, because none of them belongs on the public internet:

* the **installed Windows 98 SE machine** (`images/win98se-base.img.xz`, 218 MB
  of git-lfs - a full Windows install with the product key inside it).  The rig
  that *makes* one is here (`tests/win9x_install.py`, `docs/RUNBOOK.md` §5); the
  disk is not, and `images/` is gitignored;
* the **guest memory dumps** that were scratch files for three commits
  (`vxd*.bin`, dropped from the tree at the time anyway) and one stray Watcom
  warning log (`vq.err`);
* the **private remote's hostname**, and the absolute home directory of the
  machine the audit ran on - both rewritten to `$HOME` / "the private upstream
  repository" below;
* and, found while doing that: `tools/check_pitfalls.py`'s own rule 9 matched
  one hardcoded home directory, so the string it was written to prevent was
  *in the linter*, and it could not have caught the same mistake under any
  other name.  The rule matches the shape of an absolute home path now
  (`/(home|Users)/<someone>`).

The history was rewritten for the first two (the commits are otherwise exactly
what the development tree has, all 80 of them); the remote is re-pointed rather
than rewritten, because it is configuration, not content.

The dated entries below and in `STATUS.md` still say "lfs image": that is what
the development tree had, and an entry that records a day is left as it was
written - the file itself is not here (see the top of this page).

---

A pass over `~/win98/virtio9x` to answer "is what is in here what it says it
is?", before adding to it.  Everything below was checked on the machine, with
the command that checks it.  The 2026-12-25 pass is at the top; the original
2026-12-23 pass is kept below it unchanged, because the way things broke the
first time is part of the record.

## 2026-12-25 (round 5): the review pass - what the tree looked like before and after

This pass was not "does it build" but "is what it says true": the SCSI question
(no DOS driver?), the two places the code itself says careful, the display, the
rest of the drivers, and the two CI gates that were red.  The findings are in
`STATUS.md`'s round-5 section; this table is the audit result.

| Check | Result |
|---|---|
| `bash tools/build_dos.sh all` | VBLK `65489` (47 headroom), VSCSI `65333` (203), VRNG `53387`, VSERIAL `54801`, VNET `29783`, V9PFAT `61937` - all under the 64K ceiling, and **VBLK.SYS is 47 bytes from it**: the block-size check that was added costs 74 bytes and the two dead debug knobs that were removed paid for part of it |
| `tests/run_all.sh` on `-M pc` | **18 passed, 0 failed, 0 skipped** (after the four fixes) |
| `tests/run_all.sh` on `-M q35` | **18 passed, 0 failed, 0 skipped** |
| `tests/win9x_check.sh` (real DDK) | `win9x_check: ok` - the two `.MPD`s link and check out, and the generated import library still reproduces `scsiport.lib`'s imports |
| `tests/win9x_check.sh` (no DDK, what CI runs) | `win9x_check: ok` - **it was failing before this pass**: the stub link had no `v9x_log`, which `win9x/common/virtio32.c` calls, so CI's `win9x-build` job was red for a reason unrelated to what it checks |
| `tools/sast.sh` | `PASS` - **it was failing before this pass**: shellcheck 0.10.0 reports five warnings in `tests/win9x_*.sh` that older versions did not, and the job treats any output as failure |
| `tests/win9x_run.sh gpu vga` | **PASS** - one `SYS_DEVICE_INIT`, the re-present loop clean, the host showing every bar (the open item of `docs/virtio-gpu.md` 5.4 was the rig's double load) |
| `tools/make_release.sh` (new) | four archives + `SHA256SUMS`; run twice on one tree, byte-identical (the reproducibility claim is checked, not asserted) |
| `python3 tools/check_pitfalls.py` | `0 error(s), 0 warning(s)` with **three rules added** (the 32-bit SCSI chain order, the SRB run length, and preprocessor directives inside an expression - each one a bug this pass found) |

What it means in one paragraph: the DOS half was already finished and stays
finished; the 9x half gained a *verified* display bring-up (its device half, not
the DDI) and two storage-miniport bugs that no test could have caught while the
miniport does not load - which is the honest state of "reviewed but not run" -
plus one 9x receive-path bug that only a machine run will confirm.  The two red
CI gates are worth more than any of it: a gate that fails on the tree it guards
is a gate nobody reads.

## 2026-12-25: the tree as it stands

| Check | Result |
|---|---|
| `git log --oneline \| wc -l` | **70 commits**, `2456445 docs: the two 9x results, and the one thing in the gpu run that is still open` at the top |
| `git status` | clean; **in sync with `upstream/master`** (`git fetch` then `git status -sb` - no ahead/behind) |
| `git remote -v` | `upstream the private upstream repository` |
| commit identity | `Celebratedfox9185 <celebratedfox9185@users.noreply.github.com>` on the last commit, and no per-command override anywhere in the scripts |
| `python3 tools/check_pitfalls.py` | `0 error(s), 0 warning(s)` |
| `bash tools/build_dos.sh all` | VBLK `64471` (1065 headroom), VSCSI `64317` (1219), VRNG `52247` (13289), VSERIAL `53851` (11685) - every image under the 64K DOS ceiling, and VBLK/VSCSI are as tight as they have ever been |
| `tests/run_all.sh` | **18 passed, 0 failed** (16 tests, two of which add the host-screenshot check) on `-M pc`, 2026-12-25 01:52 |
| `MACHINE=q35 tests/run_all.sh` | the same suite on **q35** - the machine type the pack exists for (`STATUS.md` has the run) |
| `tests/win9x_check.sh` | `win9x_check: ok` - `vscsi9x.mpd` and `vblk9x.mpd` link against the real 98 DDK, the five DDK-free VxDs build with their DDB checked, and the generated import library still reproduces `scsiport.lib`'s imports |
| `tests/win9x_input.sh mouse` | **PARTIAL** - the VxD brings the modern transport up (`result ok=1`) and no events arrive; *and* `SYS_DEVICE_INIT` runs twice in one boot (new, see `STATUS.md`) |
| `tests/win9x_console.sh` | see `STATUS.md` for the last run; the loader is no longer the question for any VxD |
| `python3 tools/check_docs.py` | every `doc/`, `dos/`, `win9x/`, `tests/`, `tools/` path named in the markdown exists, and every page in `docs/` is linked from the README's Docs table (the checker is new in this pass) |

What that means in one paragraph: the DOS half of the pack is finished and
tested on two chipsets; the 9x half has a working VxD foundation, three devices
that run on the machine (display, host directory, input bring-up) and one that
loads (net); and **every remaining 9x blocker is in Windows' own device layer**
- a 98 SE install that enumerates no PCI function, and a driver that is being
initialised twice - rather than in the virtio code, which is now the same code
on both guests in four places (`v9p/vfs/vfat`, `vgpu_wire.h`, the transport,
the logger).

### Things this pass fixed or found in the tree itself

* **`tests/run_all.sh` had no way to run on q35** - the harness has had
  `--machine` all along, the suite never passed it.  It does now (`MACHINE=`),
  which is what turns "the q35 story" in `docs/ROADMAP.md` from prose into a
  test.
* **`tools/check_docs.py`** (new): the docs name files constantly, so a
  missing one is a broken claim; it also reports a page in `docs/` that the
  README does not link, which is how a page stops being read.
* **`docs/ROADMAP.md` was a revision behind** (status date 2026-12-22, tier 0
  still listing the INT 13h hook and the rng driver as open, the 9x rows still
  saying "not linked yet").  Rewritten against the tree, with the old reasoning
  kept where it still explains *why*.
* **`docs/win9x-vxd-load.md` and `docs/win9x-plan.md` kept a stale "the loader
  still refuses every file" paragraph** under their resolved/explanatory
  sections.  Both now say what the measurement actually established.
* **`STATUS.md`'s own "Not done yet" list** (in the 9x section) still listed
  `vblk9x.mpd`, `vrng9x.vxd` and the NDIS miniport as unwritten, two rounds
  after all three were built.
* eight stray `*.err` files sit in the repository root (`v9p.err`, `vq.err`,
  `vdir.err`, ...): Watcom warning logs from manual compiles during debugging.
  They are gitignored (`*.err`), so they never reach a commit, but they are not
  where a build puts anything - `tools/build_dos.sh` writes no `.err` at all -
  and a reader may take them for build output.  Safe to delete; not deleted
  here because they are evidence of the last manual build.

## Git and the remote

| Check | Result |
|---|---|
| `git log --oneline` | 33 commits, `4a7b41b docs: the 9x registration survives a boot; IOS still does not load it` at the top |
| `git status --short` | clean (before this round's work) |
| `git remote -v` | `upstream the private upstream repository` |
| `git ls-remote upstream` | `refs/heads/master = 4a7b41b...` - **the local tree and the Gitea repository were in sync** |
| `git config user.name/email` | `Celebratedfox9185` / `celebratedfox9185@users.noreply.github.com` - the pseudonym rule holds (and is in `~/.gitconfig`, so no per-command overrides) |
| `git lfs env` | on the dev machine: endpoint `the private upstream forge's LFS endpoint`, with `images/win98se-base.img.xz` as the only lfs file (218 MB on disk) - **this published mirror does not carry it** (see the top of this page) |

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
