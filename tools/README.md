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

## Checking the tree itself

| Tool | What it does |
|---|---|
| `check_pitfalls.py` | the linter of this project's own rules - every rule came out of a real bug (an image that is not in lfs, a DOS driver over 64K, a decorated entry point, ...) |
| `check_docs.py` | the documents name files constantly (`dos/common/vfat.c`, `docs/dos-9p.md` §8), so a page can describe a tree that no longer exists: this checks that every `docs/`/`dos/`/`win9x/`/`tests/`/`tools/` path a page names is there, and that no page in `docs/` has fallen out of the README's Docs table.  `--strict` makes it a gate |
| `sast.sh` | the SAST pass CI runs: the pitfall linter, the documentation check, cppcheck, shellcheck, a secret scan |
| `ci_deps.sh` | fetches the toolchain and the test media into `~/tools` and `~/dl` (no root: it unpacks Debian packages with `dpkg-deb -x`) |
| `build_dos.sh`, `build_win9x.sh` | the two builds |

`build_win9x.sh net` is the one target that needs no closed DDK at all: the
NDIS 4.0 interface header is this tree's own (`win9x/inc/ndis4x.h`) and the
import library is generated (`mkimplib.py` from `omfsyms.py`'s output), so CI
builds and checks it in full.
