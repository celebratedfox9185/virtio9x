# tools - what each one is for

Everything here runs on the host (Python 3, no Windows tools).  The build
scripts are in this directory too; the two that matter are `build_dos.sh`
(OpenWatcom + nasm for the 16-bit drivers) and `build_win9x.sh` (the PE
miniports and the VxDs).

## Inspecting what came out

| Tool | Reads | Answers |
|---|---|---|
| `dumppe.py` | a PE32 image (a 9x `.MPD`/`.SYS` miniport) | machine, subsystem, image base, entry point, exports, imports - and `--check` is the gate: native subsystem, exported `DriverEntry`, undecorated imports |
| `dumple.py` | an LE image (a 9x `.VXD`) | module level, objects, the resident/non-resident name tables (what a VxD exports), imported modules; follows the MZ stub VxDs carry |
| `vxdpatch.py` | an LE VxD, read the way the loader reads it | resolves the Device Descriptor Block through the LE **entry table** and the object **page map** (not by scanning for a signature), prints the DDB field by field and the load-time relocations, and patches individual fields for experiments (`--name`, `--sdk`, `--win-version`, `--zero-eip`, `--entry-flags`, `--vxd-id`, `--control-proc`, `--init-order`, `--align-pages`, `--module-flags`) |
| `vxdpost.py` | the last step of a VxD link | writes the LE object types and DDB values MS's own linker writes (the object types 9x knows, `DDB_SDK_Version`, device version, the `Prev`/`Size`/`Rsv` initialisers, the target Windows version); `--verify` is the gate, `--fix` is what `tools/build_win9x.sh` runs |
| `peimport.py` | a PE32 image | each import module and entry with its IAT address, and for a chosen symbol every call site with the bytes before it - which is how the interface facts of 9x's own drivers were read off them |
| `omfsyms.py` | Watcom (OMF) objects | the symbols the objects still need, subtracting everything they define themselves; this is what generates the NDIS import library |
| `dumphive.py` | a 9x `SYSTEM.DAT` | the registry as text, which is how a driver's device node, its `Enum` entry and the values the wrapper reads were checked on a real machine |

## Building the link inputs a 9x driver needs

| Tool | What it makes | Why it exists |
|---|---|---|
| `mkimplib.py` | a Microsoft-style COFF *import library* | the 9x DDK ships no NDIS library a Watcom link can read (its `libndis.lib` is OMF), so the import library for `NDIS.SYS` is generated here - in the layout MSVC's own `lib.exe` uses, which is the one `scsiport.lib` is in and the one wlink reads.  `--allow` makes it a gate: a service that is not in the allow-list fails the build |
| `mpdpost.py` | fixes the import module name of a linked image | wlink writes `SCSIPORT.dll`/`NDIS.dll` (to a PE writer an import always comes from a DLL); the 9x loaders resolve `SCSIPORT.SYS`/`NDIS.SYS`, so the name is rewritten in place and the image is checked as a 9x driver image |
| `mbr.asm` | the boot code of a partitioned test disk | a partition table alone is not a bootable disk, which is what the 9x install rig found out the hard way |

## Making the install media

| Tool | What it makes |
|---|---|
| `mkmedia.py` | the floppy and CD images the release also ships.  `floppy` builds a 1.44 MB FAT12 image with mtools - the DOS one boots, carrying the FreeDOS kernel and shell out of `$FD_BOOT` and a `FDCONFIG.SYS` that loads the drivers; the 9x one is a data floppy.  `iso` writes a real ISO-9660 (level 2, with `DOCS/`) by hand - no genisoimage/xorriso, which this machine does not have and CI should not need - and, for DOS, an El Torito boot catalog whose boot image is that floppy, so the CD boots.  `make_release.sh` runs both from the tree it just packed |

## Checking the tree itself

| Tool | What it does |
|---|---|
| `check_pitfalls.py` | the linter of this project's own rules - every rule came out of a real bug (a 700 MB Windows install that would get committed, a DOS driver over 64K, a decorated entry point, an assembly file with no `segment` directive, ...) |
| `check_images.py` | reads back what the *build* produced, the way a loader reads it: a `.SYS` is a device header at offset 0 (the attribute word, the strategy and interrupt offsets inside the image, the device name), the image has to end exactly where the linker's `_resident_end` label says (a driver that reserves memory past its own end hands DOS that address), a `.MPD` is a PE32 and a `.VXD` is an LE - the two formats are not interchangeable, and one of them was linked as the other once.  It also reads the release's media: the floppy's boot record and BPB, and the ISO's El Torito chain (the boot record descriptor at sector 17, the catalog it points to, the entry's load block) - the three off-by-ones that made the first bootable CD silently unbootable |
| `check_tests.py` | the suite's own wiring: every name in `tests/run_all.sh`'s default list has a function (a misspelled one fails *silently* - `t_v9pfat: command not found`), every function is in the list or says why not, no `expect` pattern is empty, every artefact a test loads is built by `build_dos.sh` (and a `.SYS` by a function the `all` case really calls), and no `tests/e2e_*.txt` is orphaned |
| `check_docs.py` | the documents name files constantly (`dos/common/vfat.c`, `docs/dos-9p.md` §8), so a page can describe a tree that no longer exists: this checks that every `docs/`/`dos/`/`win9x/`/`tests/`/`tools/` path a page names is there, and that no page in `docs/` has fallen out of the README's Docs table.  `--strict` makes it a gate |
| `check_linters.py` | proves the python linter is looking at something: it writes four short files (an undefined name, a closure over a loop variable, an unused import, and one clean file) and fails if ruff does not report the three and only the three.  A linter that runs over nothing passes, which is the one way a gate becomes a decoration |
| `sast.sh` | the SAST pass CI runs (and `make lint`): the four checks above plus the documentation check, **ruff** over the Python (rule set in `ruff.toml`, binary fetched by `ci_deps.sh`), cppcheck over every C file in the tree, `gcc -fsyntax-only -fanalyzer` over the ones gcc can parse, shellcheck, python syntax and a secret scan.  `--quick` is the fast subset (the project tools, the python lint and the linter self-test) that `install_hooks.sh` puts in front of a commit |
| `install_hooks.sh` | installs (or removes) the git `pre-commit` hook that runs `tools/sast.sh --quick` |
| `ci_deps.sh` | fetches the toolchain, the test media and the python linter into `~/tools` and `~/dl` (no root: it unpacks Debian packages with `dpkg-deb -x`, and `ci_deps.sh ruff` fetches just ruff, which is what the CI `sast` job wants) |
| `build_dos.sh`, `build_win9x.sh` | the two builds |

The `Makefile` at the top of the tree is a thin wrapper over the scripts -
`make build`, `make lint`, `make test`, `make check` - so the common things are
the obvious guesses they should be.

`build_win9x.sh net` is the one target that needs no closed DDK at all: the
NDIS 4.0 interface header is this tree's own (`win9x/inc/ndis4x.h`) and the
import library is generated (`mkimplib.py` from `omfsyms.py`'s output), so CI
builds and checks it in full.
