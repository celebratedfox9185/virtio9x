# virtio-gpu for DOS and Windows 9x

This is the design of the display driver for `virtio-gpu`: what the device is,
what the DOS front end does today (verified), how the Windows 9x side is put
together, and where 3D (virgl / venus / a Direct3D HAL) plugs in without any of
it being re-cut.  `STATUS.md` has the per-driver detail, `README.md` the status
table, and `docs/RUNBOOK.md` how to build and run the tests.

Why a display driver at all, for both guests: on a modern chipset (`q35`) there
is no VGA and no legacy video path left.  Both DOS and 9x ask the firmware for
a video mode (`INT 10h`), and the only thing that answers is what the *machine*
provides - on a `virtio-vga` that is the device's own VGA compatibility window
and its video BIOS at `C000`, which is a 1990s text/keyboard console and
nothing more.  A guest that wants a framebuffer of its own, in a mode of its
own, with pixels that are *its* pixels, needs a driver exactly as much as it
needs one for its disks.

The two guests reach the same device through the same command layer, and the
same code shape runs twice:

| | DOS (real mode, 16-bit) | Windows 9x (32-bit VxD) |
|---|---|---|
| the program's view | a VESA/VBE provider on `INT 10h` (`VGPU.EXE`) | the GDI display driver (a DIB-engine driver) |
| the pixels it draws into | a 64 KB banked window, or the LFB | the system-memory DIB, or the LFB |
| the guest-side framebuffer | a shadow in guest RAM above 1 MB | the same |
| the core | `dos/common/vgpu.c` (verified) | `win9x/gpu/*` (the same file, 32-bit) |

---

## 1. The device

virtio-gpu is a *command* device.  One control queue (queue 0) carries
request/response pairs; a second queue (the cursor queue) exists for a hardware
cursor and is unused here.  Everything the guest wants done is a command:

```
        +------------------+        controlq (queue 0)          +--------+
        | VGPU.EXE         |  ----  request  ------------------> |        |
        | (a VBE provider) |  <---  response -------------------  |  QEMU  |
        +------------------+                                     +--------+
             |  pixels (guest RAM, contiguous, page aligned)
             +------------------- TRANSFER_TO_HOST_2D --------> the resource
                              ... and RESOURCE_FLUSH ----------> the scanout
```

Five properties of the device shape both drivers, and each one was measured
rather than assumed (the QEMU log lines are quoted where they matter):

1. **It is modern-only.**  QEMU's `virtio-gpu-pci` and `virtio-vga` have no
   0.9.5 I/O window at all: the four windows (common configuration, notify,
   ISR, device configuration) come from PCI capabilities and live in a *memory*
   BAR, far above what a real-mode 16-bit offset can reach.  The DOS side
   therefore uses the virtio 1.0 transport (`dos/common/virtio1.c`) and the
   unreal-mode window above 1 MB (`dos/common/flat16.asm`) - the same two
   pieces virtio-input forced into the tree.  On the rig:
   `virtio1: caps common=FE801000 notify=FE803000/00000004 isr=FE801800
   device=FE802000` and `queue 0 num=256 phys=00027D00`.  The front end still
   drives a transitional device through the legacy calls when it finds one, so
   an older emulator's virtio-gpu works too.
2. **The scanout is not the resource.**  `SET_SCANOUT` says "show this resource
   on this scanout"; `RESOURCE_FLUSH` says "the resource changed".  A driver
   that transfers pixels but never flushes shows nothing, and one that flushes
   without a scanout shows nothing either.  Both are separate commands, and
   both are part of the DOS "present" below.
3. **The pixels live in guest memory, and they are copied.**  A 2D resource is
   a host-side object; the guest attaches *its own* memory to it
   (`RESOURCE_ATTACH_BACKING`) and afterwards `TRANSFER_TO_HOST_2D` is what
   moves bytes across.  The backing has to be **contiguous and page aligned**
   (QEMU refuses an entry whose address has low bits set), which is why §3 has
   a memory hunt in it.
4. **The 2D path implements the 32-bit formats.**  On the hosts this pack has
   been tested against, `RESOURCE_CREATE_2D` accepts the 32-bit layouts
   (`B8G8R8X8` and friends) and not the 15/16/24-bit ones, which is why the DOS
   mode table is 32bpp-only and why the driver *probes* the format at start-up
   instead of assuming one: `VGPU: pixel format 2 (32bpp, red@16 green@8
   blue@0)`.  The format table in the core (`vgpu_fmt()`) carries the 16-bit
   layouts as well, for a host that does implement them, and the mode info a
   VBE program reads is built from the *negotiated* format's masks - so a
   host that takes `B5G6R5` instead gets a correct 16bpp mode, not a blue one.
5. **Everything else is on the same queue**: `GET_DISPLAY_INFO` (which scanouts
   exist and how big they are - `scanouts=1 scanout0=1280x800` in the rig),
   `GET_EDID` (248 bytes here), and the whole 3D block (§4: `GET_CAPSET_INFO`,
   contexts, `SUBMIT_3D`, blobs).  There is no second interface to bring up.

The request header is 24 bytes (`type`, `flags`, `fence_id`, `context id`,
`ring_idx`) and the response is the same header with the answer's type in it
(`0x1100` = OK, no data; `0x1200`+ = an error).  The core builds requests byte
by byte into a flat buffer (`put32`/`put64`) rather than through packed C
structs: a 16-bit compiler's idea of alignment is not the wire's, and this pack
has been bitten by that before (`docs/86box-virtio-bugs.md`).

## 2. The 2D path, and what a "present" is

The pictures above and below are the whole 2D story: create a resource, attach
the guest's own memory to it, put it on a scanout, then for each changed
rectangle `TRANSFER_TO_HOST_2D` (guest memory -> the host's copy) followed by
`RESOURCE_FLUSH` (the host's copy -> the screen).  The DOS front end calls the
pair "present" and there are three ways to trigger it:

* the program asks (the driver's own `4FF0`, or a rectangle through `4FF2`);
* `4F07` - VBE's "set display start", which in a 32bpp direct-colour mode is
  exactly a flip, and therefore the closest thing a stock VBE program has to a
  "present";
* the timer (`SYNC=<n>`), for a program that draws and never asks.

Two things about the copy are worth writing down because they cost time:

* **It is a copy, not a mapping.**  Without a blob resource (§4) the host has
  its own backing store and every present is a memcpy of the dirty rectangle
  inside QEMU.  That is fine at the sizes a DOS framebuffer has (a full
  800x600x32 present is 1.9 MB) and it is why the driver tracks a *dirty
  rectangle* rather than presenting the whole frame.
* **The dirty rectangle is a rectangle, not a list.**  A program that writes
  two distant scanlines pays for the rows in between.  That is the same
  trade-off every banked VBE driver makes, and it is why the front end folds
  the window's own content in on every bank move (§3): that is the moment the
  driver learns what the program wrote.

## 3. The DOS driver: `VGPU.EXE`, a VBE provider on `INT 10h`

`dos/gpu/vgpu_tsr.c` (+ the entry stubs in `dos/gpu/vgpu_int.asm`) is a
resident program that takes `INT 10h` over and answers it the way a VGA BIOS's
VBE implementation would, so an ordinary DOS program gets a framebuffer without
knowing anything about virtio.  It is installed from `AUTOEXEC.BAT`:

```
VGPU.EXE [LFB=<hex>] [SIZE=<kb>] [SYNC=<n>] [3D] [DBG] [QUIET]
```

| option | what it does |
|---|---|
| `LFB=<hex>` | the physical address of the shadow (for a machine whose memory map is odd) |
| `SIZE=<kb>` | how much of it to keep (default 4 MB; the modes above 3 MB are marked "too big") |
| `SYNC=<n>` | present from the timer, at most every `n` ticks (default 0 = only when asked) |
| `3D` | also ask for the 3D features and record which capsets the host offers |
| `DBG` / `QUIET` | the running commentary on COM1 / only the lines that matter |

### 3.1 The pixel path

```
 DOS program              VGPU.EXE                        the device
 -----------              --------                        ----------
 writes to the  ---->  a 64 KB banked window  ---->  the shadow (contiguous,
 VBE window            (a DOS block we took)          page-aligned guest RAM
 (or to the LFB,                                     above 1 MB)
  if it can      ---->  TRANSFER_TO_HOST_2D  ---->  the resource
  address it                 + RESOURCE_FLUSH    --->  the scanout
  linear)
```

The window is what makes this work in *real mode*: VBE's classic banked model
needs no extender, only `INT 10h 4F05` to move a 64 KB window over the frame -
and that call is where the driver takes the window's content back into the
shadow and hands the next bank over.  A program with a 32-bit extender (or with
the unreal-mode window of `dos/common/flat16.asm`) writes the LFB directly,
which the mode info advertises; presentation is then whatever it calls.

The shadow is not a convenience: this host has no `udmabuf`, so a *blob*
resource (host memory the guest writes directly, §4) is not available, and the
resource has to be backed by guest memory the device copies out of.  That
memory must be contiguous, page aligned and above 1 MB, which DOS cannot
describe - and *that* is the one genuinely awkward part of the driver:

* `INT 15h AX=E820h` is the documented answer, and **on this rig it does not
  work**: both entry sizes set the carry on the *first* call
  (`VGPU: E820 with 24 byte entries answered 1 on the 1th entry`), which is how
  a firmware says "I have no E820".  `INT 15h AX=E801h` - the older
  two-number map - answers immediately (`1-16 MB 15360 KB`), so that is what
  the driver ends up using (`from map method 3`), and the *order* of the three
  attempts plus what each one answered is part of the log.  "The firmware has
  no usable memory above 1 MB" and "my map reader is broken" are very different
  statements, and a display driver that cannot tell them apart is not
  diagnosable.
* The block the driver takes is the *top* of the largest usable region, 4 KB
  aligned down, and it is proven before use: a pattern written, read back at
  both ends, and read back after a partial overwrite - which also catches an
  A20 gate that is off (then the second write lands on top of the first).
* `dos/tools/e820test.c` (`E820TEST.EXE`, `tests/run_all.sh e820`) is the tool
  that answers "which of the three calls does this firmware implement", on any
  machine, without a display driver in the way.

### 3.2 The modes, and what a program sees

Five modes, all 32bpp, all in VBE's *vendor* range (`0x140`+) because the
standard `0x110`-`0x11F` numbers are the 15/16/24bpp modes and claiming `0x118`
for a 32bpp mode would be a lie in the one place a program looks first:

| mode | size | | mode | size |
|---|---|---|---|---|
| `0x140` | 640x480 | | `0x143` | 1280x1024 |
| `0x141` | 800x600 | | `0x144` | 1600x1200 |
| `0x142` | 1024x768 | | | |

`4F00` hands out a controller block whose signature is `"VESA"` and whose OEM
string is `"virtio9x VBE 3.0"` (the tool prints it, and that string is how a
program - or a test - tells *which* VBE driver answered: on this rig there is a
`virtio-vga` video BIOS underneath us in the chain).  `4F01` fills a mode info
whose masks, bytes-per-scanline and LFB address all come out of the negotiated
format and the shadow, and `4F02`/`4F03` set and report the mode.  `4F02` asks
for the linear framebuffer bit (we always offer one).

A `4F02` for a mode this driver does not publish is **chained** to the previous
`INT 10h` handler - on this rig the video BIOS has a full VBE mode list of its
own, and on a machine with a real VGA that is where `320x200x8` lives.  The
driver remembers that somebody else's mode is on the screen (`stale`) and puts
its own resource back on the scanout at the next present.

### 3.3 The driver's own calls: `4FF0`-`4FF2`

VBE's `0x400`-`0x4FF` range is vendor specific, and these three live there:

| call | in | out |
|---|---|---|
| `4FF0` | - | present now: fold the window in, move the dirty rectangle and flush it |
| `4FF1` | `ES:DI` -> a `vbe_if` block | the driver's whole state (mode, stride, LFB, the shadow, the window, the bank, the negotiated format, the device's features and capsets, and the command/present/error counters) |
| `4FF2` | `CX`,`DX`,`SI`,`DI` = x, y, w, h | present one rectangle |

`4FF1` is how a test (or a curious program) sees what the driver found without
guessing: `dos/tools/vgputest.c` prints it, and the 3D question - "could this
host speak virgl or venus?" - is answered there *even in a 2D-only build*,
because the capsets are read at start-up either way.  The block's layout is
`vbe_if` in `dos/inc/vgpu.h` (magic `'VGP9'`, version 1).

### 3.4 Presenting from the timer, and the bug that was in the way

`SYNC=<n>` hooks `INT 08h` and presents from the tick, which is what a program
that has never heard of `4FF0` relies on (VBE has no present call at all).

Two measurements are in `dos/gpu/vgpu_int.asm` as comments, because both cost a
round of debugging:

* **`INT 1Ch` is not called on this machine.**  The classic place for a DOS
  TSR's periodic work is the "user timer tick" `INT 1Ch`, which the BIOS is
  supposed to call from the end of its own `08h` handler.  SeaBIOS does not, so
  a driver hooked there never ticks: the picture stayed black while every
  counter said the driver was fine.  Hence `INT 08h`.
* **The previous `08h` handler must not be *called*.**  The usual TSR idiom -
  `pushf` / `call far [old08]`, so the old handler's `IRET` returns to us - is
  wrong here: on FreeDOS the vector at install time is the kernel's own IRQ
  entry (`0070:000F` in the rig), which is written to be *entered by the
  hardware*.  It switches to a stack of its own and returns to the interrupted
  code itself, so a call into it never comes back.  The guest ended up with a
  frame its handlers did not agree on, took a `#DB` it could not dispatch and
  reset - reproducibly, within seconds of `VGPU.EXE SYNC=3`
  (`-d int,cpu_reset` showed the `#DB` storm; sampling the CPU over the QEMU
  monitor showed it in the BIOS's interrupt trampolines).

  The version that works does its own work **first** - on the driver's own
  stack, with interrupts off, with every register it touches pushed onto the
  *interrupted* stack - and then `jmp far` to the previous handler, which finds
  the frame exactly as the CPU left it, does the clock, sends the EOI and
  `IRET`s to whatever was interrupted.  A `jmp` needs nothing of the previous
  handler; a `call` needs it to be a well-behaved subroutine, and this one is
  not.  The cost is that the EOI is sent after our copy, which is why the work
  is bounded (one window, one rectangle) and why `SYNC=` is a divider rather
  than "every tick".

### 3.5 Installing it

`VGPU.EXE` finds the device (`vdev_scan()`, type 16 = virtio-gpu, matched on
the PCI *subsystem* id like the rest of the pack), brings the transport and the
control queue up (`vgpu_attach()`), probes the pixel format, finds the shadow,
reads the EDID, sets a first mode and then goes resident: `INT 10h` always, and
`INT 08h` only when `SYNC=` asked for it - a driver that presents only when
asked has no business in the timer chain, and every hook that is not there is a
hook that cannot break somebody else's.  The residency is the usual DOS
paragraph arithmetic (`INT 21h AH=4Ah` down to the stack top, then `AH=31h`),
and the driver logs the vector it installed *and* what it reads back, because a
driver that installs a hook should never assume the write landed.

`VGPU.EXE` also works under a VGA-less machine (`-vga none -device virtio-vga`
in the rig, which is what makes the harness's screenshot show exactly what our
driver put on the scanout: there is no second console to pick).  Under
`EMM386`/a DPMI host it refuses at start-up, because the unreal-mode window
cannot be opened from a V86 task (`flat_init()` reads `EFLAGS.VM` and says so).

## 4. The 3D path: what is already there, and why 2D is not in the way

The 3D half of virtio-gpu is **not a different device**: the same control queue
carries `CTX_CREATE`, `RESOURCE_CREATE_3D`, `SUBMIT_3D`, the blob commands and
the transfers, and what the host can speak is discovered through the same
`GET_CAPSET_INFO`.  `dos/common/vgpu.c` therefore already contains the whole
command layer for it - every function in the "3D path" half of `dos/inc/vgpu.h`
is the same `gpu_round()` the 2D calls use:

* `vgpu_capset_info()` / `vgpu_capset()` - what capsets the host has and the
  blob that describes one (a *capset* is an interface description: `VIRGL` for a
  Gallium command stream, `VENUS` for Vulkan, `CROSS_DOMAIN` for a Windows
  guest's shared resources).
* `vgpu_ctx_create()` / `vgpu_ctx_destroy()` - a context is the thing a command
  stream is submitted to, and with `VIRTIO_GPU_F_CONTEXT_INIT` the context says
  *which* capset it speaks (that is how one device serves a GL guest and a
  Vulkan guest at the same time; the kernel byte is already written by
  `vgpu_ctx_create()`).
* `vgpu_res_create_3d()`, `vgpu_ctx_attach()`, `vgpu_submit_3d()` - the 3D
  resource, its binding flags, and a command stream submitted as a *separate
  descriptor* (which is how a stream of more than one buffer's worth is
  submitted at all, and how Linux does it).
* `vgpu_blob_create()` / `vgpu_blob_map()` / `vgpu_set_scanout_blob()` - a blob
  is host memory the guest is allowed to write directly, i.e. *no transfer at
  all*, which is the path a 3D driver wants.  Whether a host can do it is a
  runtime property (QEMU only offers the feature when it has `udmabuf` or
  `rutabaga`), so the driver asks and records the answer rather than assuming:
  on both machines this pack has been tested on, `RESOURCE_BLOB` is not in the
  feature word at all, and the probe prints that.

**The engine abstraction is the design point that keeps a 3D front end from
being a re-cut.**  `vgpu_state.engine` (`VGPU_ENGINE_NONE` / `_2D` / `_BLOB` /
`_VIRGL` / `_VENUS`) is what "how do pixels get to the host" is called, and the
front end asks the core for the best one this device *and this host* can do.
The 2D transfer path works everywhere, which is why it is the primary path and
not a fallback; a blob needs a host that can share memory; a 3D engine needs a
context, which is a 3D front end's business.  Nothing in the 2D path assumes
"2D only": the format probe, the feature negotiation (`3D` asks for
`VIRGL`/`UUID`/`BLOB`/`CONTEXT_INIT` - and a 2D driver deliberately does *not*,
because a 2D driver that negotiated VIRGL and never made a context would be
lying about what it supports), the capset table and the fence handling are all
in the core and shared.

Two rules those functions follow, both of which a fence-free 2D driver *and* a
3D client need:

* **A submission that must be finished before the caller returns is what this
  pack is built on** (no interrupts anywhere).  `SUBMIT_3D` therefore carries
  `VIRTIO_GPU_FLAG_FENCE` and still waits for the *response*, which the host
  only sends once the fence is done - so a command stream is complete when the
  call returns, and no fence ring is needed.
* **A 64-bit field is passed as two halves** (`lo`, `hi`) rather than as a
  `long long`: on a 16-bit target that is C library territory and the pack
  links no C library.  The 32-bit side does the same, so the two cores stay
  literally the same code.

### 4.1 What a 3D front end actually is

The core stops short of *being* a 3D driver on purpose: a 3D driver is a
command-stream translator, and there are three of them, one per capset:

| capset | what a guest front end is | who would write it |
|---|---|---|
| `VIRGL` | a Gallium driver whose command stream is built here (this is what Mesa's `virgl` does in the guest) | the largest of the three: a Gallium state tracker |
| `VENUS` | a Vulkan ICD that records Vulkan command buffers into Venus commands (Mesa's `vn` driver) | this is the "Vulkan in the guest" path, and the one that matters for `d7vk`: `d7vk` is a *userspace* Direct3D-on-Vulkan translation layer, so what it needs from us is a Vulkan ICD that is actually backed by the host GPU - i.e. venus |
| `CROSS_DOMAIN` | the Windows guest's own path (shared resources with a host-side D3D) | out of scope here: it needs a host-side Win32 D3D device |

None of those is a device driver: they are *clients* of the core, in the same
way `VGPUTEST.EXE` is a client of the VBE provider.  That is the design answer
to "do 2D now, but do not make 3D a rewrite": the command layer, the fence
rule, the context/capset model and the blob plumbing are in the core today, and
a front end adds a command-stream builder plus the guest-side API (a Gallium
target, a Vulkan ICD, or a Direct3D HAL callback table on 9x).

What is *not* there yet, honestly: no context is ever created, no capset blob
is read (`vgpu_capset()` is written and unused), and no command stream has been
built on any machine, because the rigs this pack runs on have no 3D device at
all (`capsets=0 (none: this host has no 3D device)` - a `virtio-gpu` without
`-gl` reports no `VIRGL` feature and no capsets).  The first step for anyone
picking this up is a `virtio-gpu-gl` device in the harness (a `gpu=gl` role,
one line of `-device`), which makes `capsets` non-zero and lets the existing
probe print what a context would speak; everything after that is the front
end's own work.

### 4.2 The 9x equivalent

On Windows 9x the same three choices exist, and they map onto the DDI: 9x's
Direct3D sits on the display driver's HAL callbacks (`BeginScene`, `Execute`,
`CreateTexture`, ...), i.e. the same "translate an API's command stream into
virtio-gpu commands" problem, with `RESOURCE_CREATE_3D` and a context on the
other side.  The DIB-engine part of the driver (§5) is unaffected by any of it:
a driver can present 2D through `TRANSFER_TO_HOST_2D` and later grow a 3D HAL
that submits streams into a context, because both use the same control queue
and the same engine choice.

## 5. Windows 9x: the same core, and a VxD that puts pixels on the scanout

9x's own display stack gives a driver almost exactly the shape the DOS side
already has, which is why this is a port rather than a project.  What is
written today is the *device* half of it, and it runs on the machine:
`win9x/gpu/vgpu9x.c` over `win9x/common/vgpu32.c`, which is the same command
layer as `dos/common/vgpu.c` - the same requests, the same fence rule, the same
format table, and (through `dos/inc/vgpu_wire.h`) the same definitions, so the
2D path, the format probe, the capsets and the 3D plumbing exist on both guests
as one piece of code.

| | DOS (real mode, 16-bit) | Windows 9x (32-bit VxD) |
|---|---|---|
| what runs today | `VGPU.EXE`, a VBE provider on `INT 10h` | `VGPU9X.VXD`: device bring-up, format probe, resource + scanout, colour bars |
| the program's view | VBE (`4F00`-`4F07`, `4FF0`-`4FF2`) | *not yet*: GDI is the next step, and it is the DDI (below) |
| the pixels it draws into | a 64 KB banked window, or the LFB | the VxD's own page-locked framebuffer, drawn into directly |
| the guest-side framebuffer | a shadow in guest RAM above 1 MB | the same shape: a page-locked, page-contiguous block |
| what proves it | `tests/run_all.sh gpu` / `gpu_sync` | `tests/win9x_gpu.sh` (same checker, same claims) |

### 5.1 What the VxD does, and what it deliberately does not

`VGPU9X.VXD` is a *complete, testable device driver first*, for the same reason
`vinput9x.vxd` was: what a 9x display driver needs on top of the device (GDI's
DIB engine, `BeginAccess`/`EndAccess`, the mode list, the DDI entry points) is a
different kind of work, and none of it can be debugged until the pixels really
reach the host.  So it:

* finds the virtio-gpu function and brings the **modern (virtio 1.0)** transport
  up - the same capability walk, `FEATURES_OK`, per-queue addresses and notify
  multiplier that `vinput9x.vxd` uses (virtio-gpu is modern-only, like
  virtio-input);
* asks the *device* which 2D pixel format it accepts instead of assuming one,
  and builds a mode's colours from the negotiated masks (the DOS core's rule,
  and the same table);
* takes a page-locked, page-contiguous block from VMM's page allocator
  (`_PageAllocate(PageContig|PageFixed|PageLocked)`), cuts the request buffer,
  the response buffer and the framebuffer out of it, and attaches the
  framebuffer as a 2D resource's backing - the memory the device actually reads
  and writes has to be memory it can be *given*, which a VxD's static data is
  not (`docs/dos-9p.md` §8 makes the same point for the 9P messages);
* puts the resource on scanout 0, draws eight colour bars into it, transfers and
  flushes - and prints, for each bar, where it is and what colour it should be
  (`GPUBAR 1 160,120 255 0 0`), which is the same claim `VGPUTEST.EXE` makes, so
  `tests/gpu_pixels.py` can compare the host's screenshot with what the guest
  drew *on either guest*;
* re-issues the scanout and presents again from a VMM time-out (see 5.3).

What is **not** there: GDI.  The next step is the DIB engine - 9x draws into a
system-memory DIB and asks the driver for `BeginAccess`/`EndAccess`, which is
*the same shape* as the DOS banked window plus shadow, and the copy from that
DIB into the resource is exactly the transfer this file already does (5.4).

### 5.2 The bug that kept it from finding its device

For a round, `VGPU9X.VXD` loaded on the machine and reported

```
VGPU9X: SYS_DEVICE_INIT
VGPU9X: virtio-gpu VxD for Windows 9x
VGPU9X: no virtio-gpu device on the PCI bus (devices seen: 0)
```

with the device plainly present in QEMU's command line.  The cause was in the
9x core's own PCI scan (`win9x/common/virtio32.c`), which keeps a *list of the
types this tree drives* and skips everything else - and that list had been
written when the tree had five devices: virtio-gpu and virtio-9p were added to
`type_from()` and never to the list, so both functions were recognized by name
and then dropped before they got a BAR.  It is `VTYPE_DRIVEN()` in
`win9x/inc/v9x32.h` now, next to the type definitions, so that adding a device
means editing the place a reader would look - the failure it prevents is silent
("no device") rather than loud.

The *second* bug was one layer down and hit every 9x driver: the block a device
is given memory from was named by its *linear* address, which on 9x is not a
physical address at all.  Every command then timed out
(`VGPU9X: control queue failed (2)`), which is exactly what a broken driver
looks like.  The story, the DDK recipe it turned out to be (`PageUseAlign` plus
the physical address read back from `_PageAllocate`), and the one-place fix
(`win9x/common/vxdmem.c`, checked by `v32_phys_claim()`) are in `STATUS.md`'s
2026-12-25 round-2 section; the driver here just asks for a block and gets one
it can give to the device.

### 5.3 Why the picture is re-presented from a time-out

The driver takes the scanout at `SYS_DEVICE_INIT`, i.e. *before* 9x's own VGA
driver has set a mode, and on this device (`virtio-vga`: the same control queue
plus a VGA compatibility window and a video BIOS) 9x's display driver keeps
drawing into the *legacy* window and its mode changes take the display back.  A
driver that set the scanout once and walked away would show a 9x desktop.  So
`VGPU9X.VXD` re-issues `SET_SCANOUT` + transfer from a VMM time-out (one
rectangle, on the driver's own stack, every 2 s) for five minutes - long enough
for the test to reach the desktop and take its screendump, which is what that
number is about.

The real driver will not need that: `EndAccess` is the moment it already knows
what GDI drew changed, so it will present then (`BeginAccess`/`EndAccess` *is*
the banked window of §3.1, with 9x's own callback as the bank move).  The
time-out is the honest stand-in until then, and it is also the first half of
that work.

### 5.4 The test, and the two-sided proof on 9x

`tests/win9x_gpu.sh [vga|pci|gl-vga|gl-pci]` boots the installed 98 SE twice
(once to import the registry key, once with `--virtio-gpu vga`), reads COM1 for
the driver's bring-up and its `GPUBAR` claims, takes a QMP screendump and runs
`tests/gpu_pixels.py` on the two - the same checker the DOS test uses, because
the same thing is being proved: the pixels left the guest.  With `vga` the
machine has `-vga none -device virtio-vga`, so the screenshot *is* scanout 0 -
there is no second console to pick - and a screenshot whose size is not the mode
the driver announced fails on its own.

`pci`, `gl-vga` and `gl-pci` are the other functions: the plain
`virtio-gpu-pci`, and the 3D-capable `virtio-vga-gl` / `virtio-gpu-gl-pci`.
The last two need the host to have a GL implementation (`egl-headless` wants a
DRM render node), which is a property of the host and not of the driver - on a
host without one QEMU does not come up at all, and the driver's capset line is
the measurement either way.

What the passing run says (2026-12-25, the run that closed the two bugs of
5.2), with the host's half of it on the right:

```
VGPU9X: at 00:03.00 (modern, virtio 1.0)                    |  bar 0 at (40,120): (0,0,0) ok
VXD: alloc usealign 0x1F: linear CB739000 physical 00D20000|  bar 1 at (120,120): (255,0,0) ok
virtio: physical address 00D20000, page table entry
        00D20207 (the page table agrees)                    |  bar 2 ... (0,255,0) ok
virtio: modern queue 00000000 size 00000400                 |  bar 3 ... (0,0,255) ok
VGPU9X: pixel format 2 (32bpp, red@16 green@8 blue@0)       |  bar 4 ... (255,255,0) ok
VGPU9X: EDID from the host (248 bytes)                      |  bar 5 ... (0,255,255) ok
VGPU9X: resource 1 640x480 backed by 00D22000               |  bar 6 ... (255,0,255) ok
VGPU9X: mode 640x480x32 on scanout 0                        |  bar 7 ... (255,255,255) ok
VGPU9X: drew 8 bars, presenting                             |
VGPU9X: presents=1 commands=10 errors=0                     |  (tests/gpu_pixels.py: the host
VGPU9X: re-presenting every 200 cs, time-out handle ...     |   shows every bar)
VGPU9X: result ok=1                                         |
```

Every command in that list went through the same shared command layer the DOS
driver uses, and the screenshot on the right is 640x480 - the mode the driver
announced, which the checker checks rather than assumes.

One thing in that run was *not* finished, and it was written down here rather
than left as a surprise: after the first present, the re-present from the
time-out began to fail (`control queue failed (2)` on `SET_SCANOUT`) while the
picture stayed on the screen.  **It was the rig, not the driver** - the same
double load round 4 found for virtio-input and the console VxD, which the GPU
test had simply not been re-run after.  The log of that run says it plainly:
*two* `SYS_DEVICE_INIT` lines, *two* `_PageAllocate` blocks, *two* time-out
handles, because `tests/win9x_deploy.py` registered the VxD under
`Services\VxD` **and** in `SYSTEM.INI` `[386Enh]`.  Two instances of the driver
share one virtio-gpu function and each sets up its own control queue, so one of
them presents while the other's requests go to a ring the device is not looking
at.  With one registration the loop is clean:

```
VGPU9X: SYS_DEVICE_INIT            (once, not twice)
VGPU9X: re-presenting every 200 cs, time-out handle C1452130
VGPU9X: present 10 (errors 0)
VGPU9X: present 20 (errors 0)
VGPU9X: present 30 (errors 0)
```

and no `control queue failed` line at all - `tests/win9x_gpu.sh vga` PASSes
(2026-12-25, round 5) with the host showing every bar.  So the re-present from
a VMM time-out is reliable, which is the first half of what the real driver
will do at `EndAccess`.

### 5.5 What is left on 9x: the display driver proper

The DDI, and the machinery around it:

1. a `.DRV`/VxD that answers 9x's display DDI (`Enable`/`Disable`/`SetMode`,
   `BeginAccess`/`EndAccess`, `BitBlt`/`BitBltToScreen`, `MoveCursor`,
   `SetPalette`), with the mode list published through 9x's own path and a
   `SetMode` for a mode we do not take chained to the VDD (the same "remember
   somebody else's mode" case as `4F02` on DOS, §3.2);
2. the cursor: `UPDATE_CURSOR`/`MOVE_CURSOR` are already in the command layer
   and unused on both guests, so the hardware cursor is a matter of calling
   them from the DDI;
3. the install: a display driver's INF and 9x's own Add-New-Hardware path
   (the storage miniport's install is `docs/win9x-plan.md`'s story, and this one
   has the same shape).  One caveat from the same story, and it is the wall
   every 9x driver in this pack hits on this machine: **this 98 install
   enumerates no PCI function** (`HKLM\Enum` has no PCI branch), so
   Add-New-Hardware finds nothing to attach a display node to.  A display
   driver is reachable without it, though - 9x loads the *display* class from
   the registry (`Services\Class\Display\0000` with `Driver=<the .DRV>` and
   `DevLoader=*VDD`), which is a hand-written node of the same kind the NDIS
   miniport already loads from (`docs/net-9x.md`) - so the cheapest route to a
   9x desktop on virtio-gpu is: DDI + `BeginAccess`/`EndAccess`, a mode list,
   and a registry node that names the driver.  That is the order the storage
   stack's own story suggests (get the device half proven, then write the
   node), and the device half is what just passed its test.

The order matters and it is the DOS order backwards: on DOS the VBE provider
came first and GDI's equivalent came second; here the device path is proved and
the DDI is what turns it into a desktop.

### 5.6 The DDI in detail: 9x's side of the contract

**What 9x does.**  In 9x, GDI does not ask a driver to draw.  It draws into a
**system-memory DIB** - the "DIB engine" - and asks the display driver only for
the things that need the hardware: publish the visible bitmap, copy a changed
region into it, move the hardware cursor, set a palette.  The DDI a 9x display
driver implements is therefore a small set of entry points
(`Enable`/`Disable`/`SetMode`, `BeginAccess`/`EndAccess`,
`BitBlt`/`BitBltToScreen`/`MoveCursor`/`SetPalette`), and a driver whose device
has a linear framebuffer is the special easy case: `BeginAccess` hands GDI the
framebuffer, `EndAccess` copies back what GDI drew.  VBEMP is the reference
implementation of exactly this for a VBE device, and the 9x drivers on the
setup CD (`docs/win9x-plan.md` is how this pack reads a 9x driver: the in-box
files, `tools/dumppe.py` and an implementable contract) are the other half of
the evidence.

**Why that is the same problem as DOS.**  9x's `BeginAccess`/`EndAccess` pair
*is* the banked window of §3.1, and 9x's system-memory DIB *is* the shadow
above 1 MB.  "Realise the DIB to the screen" is `TRANSFER_TO_HOST_2D` +
`RESOURCE_FLUSH`, and the "the mode is not ours, chain it" case (§3.2 for
`4F02`) is 9x's `SetMode`, where a driver that cannot do a mode asks the VDD
for it.  So the 9x driver is:

```
 GDI ---> the DIB (system memory) ---> VGPU9X ---> TRANSFER_TO_HOST_2D
                                                     + RESOURCE_FLUSH --> scanout
```

with the *same* command layer as the DOS side (`dos/common/vgpu.c` and its
32-bit sibling `win9x/common/vgpu32.c` are one design and one protocol, and
`dos/inc/vgpu_wire.h` is literally the same file) and the `virtio32.c`
transport the pack already runs on the machine.

**What has to be established for the DDI**, in the order this pack did it for
the storage and network drivers: (1) the DDI's exact names and argument layouts,
read off an in-box display driver rather than guessed (`tools/dumppe.py`);
(2) the mode list (`IOCTL`/`EnumModes`) and how the VDD reacts to a driver that
owns the display; (3) the cursor - which is only a matter of calling
`UPDATE_CURSOR`/`MOVE_CURSOR`, because both commands are already in the shared
command layer and unused on either guest.

## 6. Tests, and CI

Everything in this file is checked on a real boot; nothing is called "done"
because it built.

| test | what it proves |
|---|---|
| `tests/run_all.sh e820` | which memory-map call this firmware implements (`E820TEST.EXE`: `E820RESULT method=3 entries=0 best=00100000+00F00000 top=01000000` - E820 sets the carry on its first call, E801 answers) - on any machine, with no display driver in the way |
| `tests/run_all.sh gpu` | the whole 2D path with the program driving it: VBE interface, mode list, mode set, drawing through the banked window, the three present calls, the shadow read back from above 1 MB, and the host's screenshot compared with the eight colour bars the guest says it drew (`tests/gpu_pixels.py`) |
| `tests/run_all.sh gpu_sync` | the same picture, presented by the *driver's own timer*: the program (`VGPUTEST.EXE TICK`) draws and presents nothing, so a picture on the host can only have come from `SYNC=3` noticing the dirty window - the case that found the `INT 08h` chaining bug of §3.4 |
| `tests/run_all.sh flat` | the unreal-mode window (§1.1), which the modern transport and the shadow both need - including the bulk `flat_copy`/`flat_fill` a framebuffer move uses (`FLATEST.EXE` now fills 256 KB, copies it, and checks both ends and an odd-length tail) |
| `tests/win9x_gpu.sh vga` | the same 2D path on Windows 98, through `VGPU9X.VXD`: the modern transport on the machine, the format the device took, a page-locked block attached as the resource's backing, the scanout, the eight bars - and the host's screendump against the guest's own `GPUBAR` claims, checked by the *same* `tests/gpu_pixels.py` |
| `tests/win9x_9p.sh` | the 9x host-directory driver (`V9P9X.VXD`, §5 of `docs/dos-9p.md` §8): the share mounts, a file reads by name, and the synthesised volume's sectors read back with `V9PATRESULT` - the DOS tool's own line |

The two GPU tests are two-sided by construction, because a headless guest
cannot see its own screen: the guest prints, for every bar, *where it is and
what colour it should be* (`GPUBAR`), the harness takes a `screendump` at the
end of the run, and `tests/gpu_pixels.py` compares the two - which covers the
window copy, the shadow, the transfer, the flush and the scanout in one check.
A screenshot whose size is not the mode the guest set fails on its own.

`tests/gpu_pixels.py` deliberately has no Pillow dependency (the CI image
installs none, and a test that skips itself when a package is missing is not a
test): it reads what QEMU actually writes for a screendump, which is a *binary
PPM* whatever the file is called - the earlier version only worked because
Pillow sniffs content rather than the name.

The rig for all of this is `tests/dos_harness.py --role gpu` (`virtio-vga` with
`-vga none`, so the screenshot is our driver's scanout and nothing else;
`--role gpu=pci` for the plain `virtio-gpu-pci` function when the guest is
expected to have no VGA at all).

For 9x, the rig pieces are the ones the other 9x tests already use
(`tests/win9x_deploy.py --start --serial`, COM1 for the result, a QMP
screendump for the pixels), and the two 9x tests above are built on them:
`tests/win9x_deploy.py --virtio-gpu vga` puts the machine on `-vga none
-device virtio-vga` so the screenshot is our scanout, `--virtio-9p DIR` shares a
host directory the way the DOS rig does (same `-virtfs`, same mount tag, same
share tree - `tests/win9x_deploy.py --virtio-9p 1` builds it), and
`tests/win9x_run.sh` is the wrapper that makes sure only one 9x VM is up at a
time (two of them fight over the one disk image, and the loser's QEMU exits
while the rig used to say nothing about it).
